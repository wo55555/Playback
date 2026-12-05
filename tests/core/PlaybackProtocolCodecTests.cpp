#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/SnappyCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/packet/PacketLifecycle.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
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

void testSnappyCodecRoundTripAndErrors() {
    using namespace playback::core::format;

    // Empty payload.
    {
        std::string compressed;
        std::string decompressed = "sentinel";
        PC_CHECK(snappy::compress({}, compressed));
        PC_CHECK(!compressed.empty());
        PC_CHECK(snappy::decompress(asBytes(compressed), decompressed));
        PC_CHECK(decompressed.empty());
    }

    // Small literals (< 4 bytes and multi-byte literal).
    for (std::string_view sample : {std::string_view{"a"}, std::string_view{"xyz"}, std::string_view{"hello snappy!"}}) {
        std::string compressed;
        std::string decompressed;
        PC_CHECK(snappy::compress(asBytes(sample), compressed));
        PC_CHECK(snappy::decompress(asBytes(compressed), decompressed));
        PC_CHECK(decompressed == sample);
    }

    // Repetitive RLE patterns exercising overlapping copy1 / copy2.
    {
        std::string rle1(1024, 'R');
        std::string rle3;
        for (int i = 0; i < 400; ++i) {
            rle3.append("ABC");
        }
        for (std::string const& sample : {rle1, rle3}) {
            std::string compressed;
            std::string decompressed;
            PC_CHECK(snappy::compress(asBytes(sample), compressed));
            PC_CHECK(compressed.size() < sample.size() / 4);
            PC_CHECK(snappy::decompress(asBytes(compressed), decompressed));
            PC_CHECK(decompressed == sample);
        }
    }

    // Large 128KB mixed literal + distant repetitive blocks (>64KB offset copy4 + copy2).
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

        std::string compressed;
        std::string decompressed;
        PC_CHECK(snappy::compress(asBytes(large), compressed));
        PC_CHECK(snappy::decompress(asBytes(compressed), decompressed));
        PC_CHECK(decompressed == large);

        // Reject when uncompressed size exceeds maxOutputBytes.
        std::string capped;
        PC_CHECK(!snappy::decompress(asBytes(compressed), capped, large.size() - 1));
    }

    // Malformed / truncated streams must be rejected cleanly.
    {
        std::string out;
        // Empty input (missing varint header).
        PC_CHECK(!snappy::decompress({}, out));
        // Overlong varint (> 32-bit).
        uint8_t const badVarint[] = {0x80, 0x80, 0x80, 0x80, 0x80};
        PC_CHECK(!snappy::decompress(badVarint, out));
        // Claims 10 uncompressed bytes, truncated after literal tag.
        uint8_t const truncatedLit[] = {0x0A, 0x08, 'a', 'b'};
        PC_CHECK(!snappy::decompress(truncatedLit, out));
        // Copy1 with offset == 0.
        uint8_t const zeroOffsetCopy[] = {0x08, 0x00, 'a', 0x01, 0x00};
        PC_CHECK(!snappy::decompress(zeroOffsetCopy, out));
        // Copy1 with offset larger than emitted bytes.
        uint8_t const oobOffsetCopy[] = {0x08, 0x00, 'a', 0x01, 0x05};
        PC_CHECK(!snappy::decompress(oobOffsetCopy, out));
    }
}

void testChunkCacheCodecRoundTripAndErrors() {
    using namespace playback::core::format;

    // Empty payload list.
    {
        std::string              compressed;
        std::vector<std::string> decoded = {"stale"};
        PC_CHECK(encodeChunkCache({}, compressed));
        PC_CHECK(decodeChunkCache(asBytes(compressed), decoded));
        PC_CHECK(decoded.empty());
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

    // Corrupted compressed stream & corrupted packed entry header.
    {
        std::vector<std::string> decoded;
        uint8_t const            badSnappy[] = {0x10, 0x01, 0x01};
        PC_CHECK(!decodeChunkCache(badSnappy, decoded));

        // Valid snappy encoding of 2 raw bytes (too short for a 4-byte length prefix).
        std::string shortPacked;
        PC_CHECK(snappy::compress(asBytes(std::string_view{"\x01\x00", 2}), shortPacked));
        PC_CHECK(!decodeChunkCache(asBytes(shortPacked), decoded));

        // Valid snappy encoding of a length prefix claiming 99 bytes with only 1 byte following.
        std::string truncatedEntry;
        PC_CHECK(snappy::compress(asBytes(std::string_view{"\x63\x00\x00\x00\xAA", 5}), truncatedEntry));
        PC_CHECK(!decodeChunkCache(asBytes(truncatedEntry), decoded));
    }
}

struct RecordedChunkEvents {
    int                                            snapshotBegins = 0;
    int                                            snapshotEnds   = 0;
    std::vector<playback::core::format::PlaybackSnapshotContext> contexts;
    std::vector<std::string>                       localPlayers;
    std::vector<std::pair<uint16_t, std::string>>  configPackets;
    std::vector<int32_t>                           levelChunks;
    std::vector<int32_t>                           subChunks;
    std::vector<std::pair<uint16_t, std::string>>  gamePackets;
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
    void onLocalCameraOffset(float x, float y, float z, float fov) override {
        mOut.cameraOffsets.push_back({x, y, z, fov});
    }
    void onNextTick() override { ++mOut.nextTicks; }
    void onUnknownAction(uint8_t /*actionId*/, std::string_view /*payload*/) override { ++mOut.unknownActions; }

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

} // namespace

void runPlaybackProtocolCodecTests() {
    testSnappyCodecRoundTripAndErrors();
    testChunkCacheCodecRoundTripAndErrors();
    testPlaybackChunkCodecRoundTripAndErrors();
    testPacketLifecycleAndIds();
    if (gProtocolCodecFailureCount != 0) {
        std::cerr << gProtocolCodecFailureCount << " PlaybackProtocolCodecTests failure(s)\n";
        std::exit(EXIT_FAILURE);
    }
}

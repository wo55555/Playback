#include "playback/platform/android/mc/TerrainReconstruction.h"

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "testing/test_framework.h"

#include <utility>

namespace playback::platform::android::mc {
namespace {

namespace Id = core::protocol::PacketIds;
using game::SerializedPacketData;
using D = game::TerrainCaptureDisposition;
using core::format::ByteBuffer;

SerializedPacketData level(int32_t dim, int32_t x, int32_t z, bool cached) {
    ByteBuffer b;
    b.writeVarInt(x);
    b.writeVarInt(z);
    b.writeVarInt(dim);
    b.writeUnsignedVarInt(UINT32_MAX - 1u);
    b.writeByte(0xff);
    b.writeByte(0xff);
    b.writeBool(cached);
    if (cached) {
        b.writeUnsignedVarInt(1);
        b.writeUnsignedInt64(123);
    }
    b.writeString("biomes");
    return {Id::FullChunkData, std::move(b.mBuffer)};
}

SerializedPacketData sub(int32_t dim, int32_t x, int32_t z, bool cached, bool legacy = false) {
    ByteBuffer b;
    b.writeBool(cached);
    b.writeVarInt(dim);
    if (legacy) {
        b.writeVarInt(x);
        b.writeVarInt(-4);
        b.writeVarInt(z);
        b.writeUnsignedInt(1);
    } else {
        b.writeUnsignedInt(static_cast<uint32_t>(x));
        b.writeUnsignedInt(static_cast<uint32_t>(-4));
        b.writeUnsignedInt(static_cast<uint32_t>(z));
        b.writeUnsignedVarInt(1);
    }
    b.writeByte(0);
    b.writeByte(2);
    b.writeByte(0);
    b.writeByte(1);
    if (!legacy) b.writeBool(true);
    b.writeString(std::string_view("\x09\x00\x01", 3));
    for (int i = 0; i < 2; ++i) {
        b.writeByte(0);
        if (!legacy) b.writeBool(false);
    }
    if (!legacy) b.writeBool(cached);
    if (cached) b.writeUnsignedInt64(456);
    return {Id::SubChunkPacket, std::move(b.mBuffer)};
}

struct Capture {
    TerrainReconstruction       state;
    bool                        resident{};
    TerrainReconstructCallbacks callbacks{
        [this](int32_t, int32_t, int32_t) { return resident; },
        [](int32_t d, int32_t x, int32_t z) { return level(d, x, z, false); },
        [](int32_t d, int32_t x, int32_t z) { return std::vector{sub(d, x, z, false)}; }
    };

    game::TerrainCaptureOutput capture(SerializedPacketData const& pkt) {
        return state.handleTerrainCapturePacket(pkt.packetId, pkt.payload, callbacks);
    }

    game::TerrainCaptureOutput drain(int32_t dim) { return state.drainReconstructed(dim, callbacks); }
};

TEST(TerrainReconstructionTest, PassesUncachedAndUnrelatedPackets) {
    Capture c;
    EXPECT_EQ(c.capture({Id::UpdateBlock, ""}).disposition, D::NotHandled);
    EXPECT_EQ(c.capture(level(0, 1, 2, false)).disposition, D::NotHandled);
    // Ordinary count, no request limit, no cache vector.
    EXPECT_EQ(c.capture({Id::FullChunkData, std::string("\x02\x04\0\x01\0\x01\x7f", 7)}).disposition, D::NotHandled);
    EXPECT_EQ(c.capture(sub(0, 1, 2, false)).disposition, D::NotHandled);
    EXPECT_EQ(c.state.pendingCount(), 0u);
}

TEST(TerrainReconstructionTest, OrdinaryCachedLevelUsesHashVectorImmediatelyAfterCacheFlag) {
    Capture c;
    auto    pkt = level(0, 1, 2, true);
    pkt.payload.replace(3, 7, 1, '\x01'); // Replace the request count and limit with count 1.
    EXPECT_EQ(c.capture(pkt).disposition, D::DeferredForReconstruction);
    EXPECT_EQ(c.state.pendingCount(), 1u);
    pkt.payload.pop_back();
    EXPECT_EQ(c.capture(pkt).disposition, D::Failed);
}

TEST(TerrainReconstructionTest, ResidentUpdatesSampleOnlyAfterNativeDispatch) {
    for (auto const& update : {level(1, -2, 3, true), sub(1, -2, 3, true)}) {
        Capture c;
        c.resident   = true;
        auto current = level(1, -2, 3, false);
        int  samples{};
        c.callbacks.serializeLevelChunk = [&](int32_t, int32_t, int32_t) {
            ++samples;
            return current;
        };
        auto const pending = c.capture(update);
        EXPECT_EQ(pending.disposition, D::DeferredForReconstruction);
        EXPECT_TRUE(pending.packets.empty());
        EXPECT_EQ(samples, 0);
        current.payload.back() = 'X'; // Native handler applied the update.
        auto const out         = c.drain(1);
        ASSERT_EQ(out.packets.size(), 2u);
        EXPECT_EQ(samples, 1);
        EXPECT_EQ(out.packets.front().payload, current.payload);
        auto const summary = extractDecodedColumnSummary(out.packets.front());
        ASSERT_TRUE(summary.has_value());
        EXPECT_EQ(summary->subChunkCount, UINT32_MAX - 1u);
        EXPECT_FALSE(summary->cacheEnabled);
    }
}

TEST(TerrainReconstructionTest, ResidentColumnsSurviveReloadAndTimelineSeek) {
    struct Sink final : core::format::IPlaybackActionSink {
        std::vector<SerializedPacketData> packets;
        void onGamePacket(uint16_t id, std::string_view bytes) override { packets.push_back({id, std::string(bytes)}); }
    };
    Capture c;
    c.resident = true;
    EXPECT_EQ(c.capture(level(-2, -320, 400, true)).disposition, D::DeferredForReconstruction);
    auto const out = c.drain(-2);
    ASSERT_EQ(out.disposition, D::ReconstructedImmediate);
    ASSERT_EQ(out.packets.size(), 2u);
    EXPECT_EQ(out.packets[0].payload, level(-2, -320, 400, false).payload);
    EXPECT_EQ(out.packets[1].payload, sub(-2, -320, 400, false).payload);

    core::format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.endSnapshot();
    for (auto const& pkt : out.packets) writer.writeGamePacket(pkt.packetId, pkt.payload);
    writer.writeNextTick();
    auto const                        bytes = writer.popBuffer();
    core::format::PlaybackChunkReader reader;
    ASSERT_TRUE(reader.open(bytes));
    Sink reload, seek;
    bool end{};
    ASSERT_TRUE(reader.readUntilNextTick(reload, end));
    reader.rewindTimeline();
    ASSERT_TRUE(reader.readUntilNextTick(seek, end));
    ASSERT_EQ(reload.packets.size(), 2u);
    ASSERT_EQ(seek.packets.size(), 2u);
    for (std::size_t i = 0; i < 2; ++i) {
        auto const summary = extractDecodedColumnSummary(out.packets[i]);
        ASSERT_TRUE(summary.has_value());
        EXPECT_EQ(summary->dimensionId, -2);
        EXPECT_EQ(summary->chunkX, -320);
        EXPECT_EQ(summary->chunkZ, 400);
        EXPECT_FALSE(summary->cacheEnabled);
        EXPECT_TRUE(summary == extractDecodedColumnSummary(reload.packets[i]));
        EXPECT_TRUE(summary == extractDecodedColumnSummary(seek.packets[i]));
    }
    seek.packets[0].payload.back() ^= 1;
    EXPECT_TRUE(extractDecodedColumnSummary(out.packets[0]) != extractDecodedColumnSummary(seek.packets[0]));
}

TEST(TerrainReconstructionTest, DeferredColumnsAreDeduplicatedAndDimensionScoped) {
    Capture c;
    EXPECT_EQ(c.capture(sub(1, -123, 78, true)).disposition, D::DeferredForReconstruction);
    EXPECT_EQ(c.capture(level(1, -123, 78, true)).disposition, D::DeferredForReconstruction);
    EXPECT_EQ(c.state.pendingCount(), 1u);
    EXPECT_EQ(c.drain(1).disposition, D::DeferredForReconstruction);
    c.resident = true;
    EXPECT_TRUE(c.drain(0).packets.empty());
    auto const out = c.drain(1);
    ASSERT_EQ(out.packets.size(), 2u);
    EXPECT_EQ(out.packets[1].payload, sub(1, -123, 78, false).payload);
    EXPECT_TRUE(c.drain(1).packets.empty());
    EXPECT_EQ(c.capture(sub(1, -123, 78, true, true)).disposition, D::DeferredForReconstruction);
    EXPECT_EQ(c.drain(1).packets.size(), 2u);
}

TEST(TerrainReconstructionTest, SubChunkOffsetsIdentifyDistinctColumns) {
    Capture c;
    auto    pkt      = sub(0, -3, 2, true);
    pkt.payload[14]  = 2;
    auto entry       = pkt.payload.substr(15);
    entry[0]         = static_cast<char>(-1);
    entry[2]         = static_cast<char>(-5);
    pkt.payload     += entry;
    EXPECT_EQ(c.capture(pkt).disposition, D::DeferredForReconstruction);
    c.resident     = true;
    auto const out = c.drain(0);
    ASSERT_EQ(out.packets.size(), 4u);
    EXPECT_EQ(out.packets[0].payload, level(0, -4, -3, false).payload);
    EXPECT_EQ(out.packets[2].payload, level(0, -3, 2, false).payload);
}

TEST(TerrainReconstructionTest, CommitPromotesOnlyConfirmedColumns) {
    Capture c;
    c.capture(level(0, 1, 2, true));
    c.state.stageDimensionTransition(1);
    c.resident = true;
    EXPECT_EQ(c.capture(sub(1, 1, 2, true)).disposition, D::DeferredForReconstruction);
    EXPECT_TRUE(c.drain(1).packets.empty());
    c.state.commitDimensionTransition(1);
    EXPECT_TRUE(c.drain(0).packets.empty());
    EXPECT_EQ(c.drain(1).packets.size(), 2u);
    EXPECT_EQ(c.state.pendingCount(), 0u);
}

TEST(TerrainReconstructionTest, AbortAndMismatchedCommitDiscardStaging) {
    for (bool abort : {true, false}) {
        Capture c;
        c.capture(level(0, 1, 2, true));
        c.state.stageDimensionTransition(1);
        c.capture(level(1, 1, 2, true));
        if (abort) c.state.abortDimensionStaging();
        else c.state.commitDimensionTransition(0);
        c.resident = true;
        EXPECT_TRUE(c.drain(1).packets.empty());
        EXPECT_EQ(c.drain(0).packets.size(), 2u);
    }
}

TEST(TerrainReconstructionTest, ClearDropsBothQueuesAndTarget) {
    Capture c;
    c.capture(level(0, 1, 2, true));
    c.state.stageDimensionTransition(1);
    c.capture(sub(1, 1, 2, true));
    c.state.clear();
    EXPECT_EQ(c.state.pendingCount(), 0u);
    c.resident = true;
    EXPECT_TRUE(c.drain(0).packets.empty());
    EXPECT_TRUE(c.drain(1).packets.empty());
    EXPECT_EQ(c.capture(level(1, 1, 2, true)).disposition, D::DeferredForReconstruction);
    EXPECT_EQ(c.drain(1).packets.size(), 2u);
}

TEST(TerrainReconstructionTest, RejectsEveryTruncationAndCorruptLengthsBeforeQueueing) {
    Capture c;
    for (auto pkt : {level(0, 1, 2, true), sub(0, 1, 2, true), sub(0, 1, 2, true, true)}) {
        while (!pkt.payload.empty()) {
            pkt.payload.pop_back();
            EXPECT_EQ(c.capture(pkt).disposition, D::Failed);
        }
    }
    auto l        = level(0, 1, 2, true);
    l.payload[11] = 100; // Blob count exceeds available bytes.
    EXPECT_EQ(c.capture(l).disposition, D::Failed);
    l.payload[11] = 1;
    l.payload[20] = 7; // Six bytes of data follow.
    EXPECT_EQ(c.capture(l).disposition, D::Failed);
    l.payload[20] = 6;
    l.payload.replace(0, 1, "\x80\x80\x80\x80\x10");
    EXPECT_EQ(c.capture(l).disposition, D::Failed);
    auto s        = sub(0, 1, 2, true);
    s.payload[20] = 100;
    EXPECT_EQ(c.capture(s).disposition, D::Failed);
    s            = sub(0, 1, 2, true);
    s.payload[0] = 2;
    EXPECT_EQ(c.capture(s).disposition, D::Failed);
    EXPECT_EQ(c.state.pendingCount(), 0u);
}

TEST(TerrainReconstructionTest, ExhaustionReportsMissingColumnAndStillEmitsHealthyColumn) {
    Capture c;
    c.capture(level(0, -5, 2, true));
    for (unsigned i = 1; i < TerrainReconstruction::kMaxDeferRetries; ++i) {
        EXPECT_EQ(c.drain(0).disposition, D::DeferredForReconstruction);
    }
    c.capture(level(0, -5, 2, true)); // A repeated packet must not reset the retry budget.
    c.capture(level(0, 7, 2, true));
    c.callbacks.isChunkResident = [](int32_t, int32_t x, int32_t) { return x == 7; };
    auto const out              = c.drain(0);
    EXPECT_EQ(out.disposition, D::Failed);
    EXPECT_TRUE(c.state.lastFailure().find("-5") != std::string_view::npos);
    ASSERT_EQ(out.packets.size(), 2u);
    EXPECT_EQ(out.packets[0].payload, level(0, 7, 2, false).payload);
    EXPECT_EQ(c.state.pendingCount(), 0u);
}

TEST(TerrainReconstructionTest, InvalidCallbackPacketsNeverPublishPartialColumns) {
    Capture c;
    c.resident                     = true;
    c.callbacks.serializeSubChunks = [](int32_t d, int32_t x, int32_t z) {
        return std::vector{sub(d, x, z, false), sub(d, x, z, true)};
    };
    auto const out = c.capture(level(0, 1, 2, true));
    EXPECT_EQ(out.disposition, D::DeferredForReconstruction);
    EXPECT_TRUE(out.packets.empty());
    EXPECT_TRUE(c.drain(0).packets.empty());
    c.callbacks.serializeSubChunks = [](int32_t, int32_t x, int32_t z) { return std::vector{sub(1, x, z, false)}; };
    for (unsigned i = 2; i < TerrainReconstruction::kMaxDeferRetries; ++i) EXPECT_TRUE(c.drain(0).packets.empty());
    EXPECT_EQ(c.drain(0).disposition, D::Failed);
    EXPECT_EQ(c.state.pendingCount(), 0u);
}

} // namespace
} // namespace playback::platform::android::mc

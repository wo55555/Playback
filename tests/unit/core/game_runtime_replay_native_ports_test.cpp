#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/ports/PacketCodec.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace playback::testing {
namespace {

namespace packets = core::protocol::PacketIds;

TEST(GameRuntimeReplayNativePortsTest, SubChunkRetriesAfterEvictionAndRejectionUntilInjectionSucceeds) {
    fakes::FakePlatformHost            host;
    fakes::ScopedFakePlatformHost      scopedHost(host);
    fakes::FakeGameRuntime             runtime;
    core::replay::ReplayPacketStreamer streamer;
    runtime.autoRunGameThreadTasks = false;
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    auto const terrain = ports::packetCodec().encodePersistentChunkPackets(
        {.biomesAndBorders = "bio", .subChunks = {{.serializedSubChunk = "data"}}}
    );
    streamer.pushExternalPacket(packets::SubChunkPacket, terrain.subChunkPayload, false, false, false);
    streamer.endExternalSnapshot();

    core::format::ByteBuffer request;
    request.writeVarInt(0);
    request.writeUnsignedVarInt(1);
    for (int i = 0; i < 3; ++i) request.writeByte(0);
    for (int i = 0; i < 3; ++i) request.writeUnsignedInt(0);
    std::array<std::string, 1> const requests{std::move(request.mBuffer)};
    uint64_t                         count{};
    auto                             send = [&] { streamer.tickSubChunkWaves(0.05f, ++count, requests); };
    send();
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    streamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(runtime.pendingGameThreadTasks.size(), 1u);
    send();
    EXPECT_EQ(streamer.pendingSubChunkCount(), 0u);
    runtime.discardGameThreadTasks();
    EXPECT_TRUE(runtime.injectedPackets.empty());

    send();
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    runtime.injectPacketResult = false;
    streamer.dispatchInjectBatch(runtime, true);
    runtime.drainGameThreadTasks();
    EXPECT_EQ(streamer.injectedFailCount(), 1u);

    send();
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    runtime.injectPacketResult = true;
    streamer.dispatchInjectBatch(runtime, true);
    runtime.drainGameThreadTasks();
    ASSERT_EQ(streamer.injectedOkCount(), 1u);
    ASSERT_EQ(runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(runtime.injectedPackets.front().first, packets::SubChunkPacket);
    EXPECT_EQ(runtime.injectedPackets.front(), runtime.injectedPackets.back());
    send();
    EXPECT_EQ(streamer.pendingSubChunkCount(), 0u);
}

} // namespace
} // namespace playback::testing

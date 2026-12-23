#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/SessionCap.h"

#include <array>
#include <chrono>
#include <future>
#include <thread>
#include <type_traits>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

static_assert(std::is_trivially_copyable_v<CapabilityBits>);
static_assert(sizeof(CapabilityBits) == 16);
static_assert(std::is_same_v<CapabilityReport, CapabilitySnapshot>);
static_assert(static_cast<std::uint8_t>(CapBit::Count) == 40);

TEST(ClientBoundaryTest, EachCapabilityMatchesItsReportFieldEvenAtTheSameRevision) {
    using Report = CapabilityReport;
    constexpr std::array fields{
        &Report::clientTick, &Report::packetCapture, &Report::packetCodec, &Report::packetReplay,
        &Report::worldLaunch, &Report::dimensionChange, &Report::worldSnapshot, &Report::chunkInjection,
        &Report::readColumnState, &Report::serializeItemRegistry, &Report::installDimensionDefinition,
        &Report::registerDimension, &Report::readDimensionDefinitions, &Report::columnRetention,
        &Report::inventoryAndHud, &Report::serverObserverFeet, &Report::persistentChunks,
        &Report::persistentBlocks, &Report::persistentItems, &Report::observerPose, &Report::cameraRoll,
        &Report::hideParticles, &Report::solidSky, &Report::seekFreeze, &Report::subjectHidden,
        &Report::entityInterpolation, &Report::observerSkinHud, &Report::firstPersonHands,
        &Report::resourcePacks, &Report::packEmbedding, &Report::fmodCapture, &Report::exportClock,
        &Report::frameCapture, &Report::offlineRender, &Report::screenPreview, &Report::blockRaycast,
        &Report::asyncExport, &Report::memoryAudio, &Report::nativeSpatialAudio, &Report::particleAging
    };
    static_assert(fields.size() == static_cast<std::size_t>(CapBit::Count));
    fake::ScopedFakeContext ctx;
    Report                  report;
    report.revision = (std::uint64_t{1} << 48) + 7;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        (report.*fields[i]).available = true;
        fake::setCapabilities(ctx, report);
        auto const bits = client::capabilityBits(ctx);
        auto const cold = client::capabilities(ctx);
        EXPECT_EQ(bits.revision, cold.revision);
        EXPECT_EQ(bits.revision, report.revision);
        EXPECT_EQ(bits.readyMask, std::uint64_t{1} << i);
        for (std::size_t j = 0; j < fields.size(); ++j) {
            EXPECT_EQ(bits.has(static_cast<CapBit>(j)), (cold.*fields[j]).available);
        }
        (report.*fields[i]).available = false;
    }
    ++report.revision;
    fake::emitCapabilitiesChanged(ctx, report);
    auto const updated = client::capabilityBits(ctx);
    EXPECT_EQ(updated.readyMask, 0u);
    EXPECT_EQ(updated.revision, report.revision);
    EXPECT_EQ(updated.revision, client::capabilities(ctx).revision);
}

TEST(ClientBoundaryTest, CapabilityBitsClearFlagsAndIgnoreInvalidIndices) {
    CapabilityBits bits{0, 42};
    bits.set(CapBit::ClientTick, true);
    bits.set(CapBit::ParticleAging, true);
    bits.set(CapBit::ClientTick, false);
    auto const expected = bits;
    for (auto bit : {CapBit::Count, static_cast<CapBit>(64), static_cast<CapBit>(255)}) {
        bits.set(bit, true);
        EXPECT_FALSE(bits.has(bit));
        EXPECT_EQ(bits, expected);
    }
    EXPECT_EQ(bits.readyMask, std::uint64_t{1} << 39);
    EXPECT_EQ(bits.revision, 42u);
}

TEST(ClientBoundaryTest, EventsPublishCapabilityAndSessionChangesUntilUninstalled) {
    std::vector<std::string> order;
    SessionState             observed;
    CapabilitySnapshot       notified;
    fake::ScopedFakeContext  ctx;
    Events                   events;
    events.capabilitiesChanged = [&](const CapabilitySnapshot& caps) {
        notified = caps;
        order.emplace_back("caps");
    };
    events.sessionChanged = [&](const SessionState& state) {
        observed = state;
        order.emplace_back("session");
    };
    EXPECT_EQ(std::get<Error>(client::installEvents(ctx, {})).code, ErrorCode::InvalidArgument);
    ASSERT_TRUE(isOk(client::installEvents(ctx, events)));
    EXPECT_EQ(std::get<Error>(client::installEvents(ctx, events)).code, ErrorCode::Busy);
    auto caps = client::capabilities(ctx);
    ++caps.revision;
    caps.clientTick            = {false, "2", "tick", "missing binding"};
    caps.worldLaunch.available = true;
    auto session               = client::sessionState(ctx);
    ++session.guard.sessionId;
    session.localPlayerUuid.emplace()[7] = 42;
    session.localIdentityTrusted         = true;
    session.worldName                    = "ridge";
    auto emit                            = [&] {
        fake::emitCapabilitiesChanged(ctx, caps);
        fake::emitSessionChanged(ctx, session);
    };
    emit();
    EXPECT_EQ(notified.revision, client::capabilities(ctx).revision);
    EXPECT_TRUE(notified.worldLaunch.available);
    EXPECT_EQ(notified.clientTick.reason, "missing binding");
    EXPECT_EQ(observed.guard, session.guard);
    EXPECT_EQ(observed.localPlayerUuid, session.localPlayerUuid);
    EXPECT_TRUE(observed.localIdentityTrusted);
    EXPECT_EQ(client::sessionState(ctx).worldName, session.worldName);
    ASSERT_TRUE(isOk(client::uninstallEvents(ctx)));
    emit();
    EXPECT_EQ(order, (std::vector<std::string>{"caps", "session"}));
}

TEST(ClientBoundaryTest, TickGrantIsConsumedOnceAndDoesNotGateUpdates) {
    std::vector<TickSample>         ticks;
    std::vector<ClientUpdateSample> updates;
    fake::ScopedFakeContext         ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    Events     events;
    events.tick   = [&](const TickSample& sample) { ticks.push_back(sample); };
    events.update = [&](const ClientUpdateSample& sample) { updates.push_back(sample); };
    ASSERT_TRUE(isOk(client::installEvents(ctx, events)));
    SimulationMode mode;
    mode.grantTick = 42;
    EXPECT_EQ(std::get<Error>(client::setSimulationMode(ctx, mode)).code, ErrorCode::InvalidArgument);
    mode.gateClientTicks = true;
    mode.isolated = mode.paused = mode.exportTimeline = true;
    mode.timeScale                                    = 0.25f;
    ASSERT_TRUE(isOk(client::setSimulationMode(ctx, mode)));
    mode.timeScale = -1.f;
    EXPECT_EQ(std::get<Error>(client::setSimulationMode(ctx, mode)).code, ErrorCode::InvalidArgument);
    EXPECT_FLOAT_EQ(fake::replayState(ctx).simulation.timeScale, 0.25f);
    fake::emitClientUpdate(ctx, {11});
    fake::emitClientTick(ctx, {7});
    fake::emitClientTick(ctx, {8});
    fake::emitClientUpdate(ctx, {33});
    ASSERT_EQ(ticks.size(), 1u);
    EXPECT_EQ(ticks.front().offlineTick, mode.grantTick);
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates.front().guard, guard);
    EXPECT_EQ(updates.back().steadyTimeNs, 33);
    ASSERT_TRUE(isOk(client::uninstallEvents(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).replayIsolation);
}

TEST(ClientBoundaryTest, CaptureModesFilterPacketsFramesAndSoundsIndependently) {
    std::vector<std::string> seen;
    fake::ScopedFakeContext  ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    Events events;
    events.dimensionPending = [&](std::int32_t) { seen.emplace_back("pending"); };
    events.localViewSample  = [&](float) { seen.emplace_back("frame"); };
    events.memorySound      = [&](const MemorySoundEvent& sound) {
        EXPECT_EQ(sound.soundName, "bell");
        ASSERT_EQ(sound.bytes.size(), 3u);
        EXPECT_EQ(sound.bytes[1], 0u);
        seen.emplace_back("sound");
    };
    events.packet = [&](const PacketView& packet) { seen.emplace_back(packet.payload); };
    ASSERT_TRUE(isOk(client::installEvents(ctx, events)));
    const std::uint8_t bytes[]{1, 0, 2};
    auto               emit = [&] {
        seen.clear();
        fake::emitDimensionTransitionPending(ctx, 2);
        fake::emitLocalViewFrame(ctx, 0.25f);
        fake::emitMemorySound(ctx, {{}, "bell", bytes, true});
        PacketView packet;
        packet.payload = "packet";
        fake::emitPacket(ctx, packet);
    };
    emit();
    EXPECT_EQ(seen, (std::vector<std::string>{"pending", "frame", "sound"}));
    ASSERT_TRUE(isOk(client::setPacketCaptureMode(ctx, PacketCaptureMode::Paused)));
    emit();
    EXPECT_EQ(seen, (std::vector<std::string>{"pending", "packet"}));
    ASSERT_TRUE(isOk(client::setPacketCaptureMode(ctx, PacketCaptureMode::Recording)));
    emit();
    EXPECT_EQ(seen, (std::vector<std::string>{"pending", "frame", "sound", "packet"}));
    ASSERT_TRUE(isOk(client::setSimulationMode(ctx, {true})));
    ASSERT_TRUE(isOk(client::setPacketCaptureMode(ctx, PacketCaptureMode::ReplayRequests)));
    emit();
    const std::string payload("a\0b", 3);
    fake::pushSubChunkRequest(ctx, payload);
    EXPECT_EQ(seen, (std::vector<std::string>{"pending", payload}));
    EXPECT_TRUE(isOk(client::uninstallEvents(ctx)));
}

TEST(ClientBoundaryTest, UninstallRejectsSelfAndReportsConcurrentCallbacksUntilTheyReturn) {
    std::promise<void>      entered, resume;
    auto                    ready = entered.get_future();
    auto                    wait  = resume.get_future();
    Status                  self  = okStatus();
    fake::ScopedFakeContext ctx;
    Events                  events;
    events.update = [&](const ClientUpdateSample&) {
        self = client::uninstallEvents(ctx);
        entered.set_value();
        wait.wait();
    };
    ASSERT_TRUE(isOk(client::installEvents(ctx, events)));
    std::thread producer([&] { fake::emitClientUpdate(ctx, {}); });
    const auto  admitted = ready.wait_for(std::chrono::seconds(2));
    const auto  count    = fake::inFlightCallbackCount(ctx);
    const auto  detached = client::uninstallEvents(ctx);
    resume.set_value();
    producer.join();
    EXPECT_EQ(admitted, std::future_status::ready);
    EXPECT_EQ(count, 1u);
    EXPECT_EQ(std::get<Error>(self).code, ErrorCode::WrongThread);
    EXPECT_EQ(std::get<Error>(detached).code, ErrorCode::Busy);
    EXPECT_EQ(fake::inFlightCallbackCount(ctx), 0u);
    EXPECT_TRUE(isOk(client::uninstallEvents(ctx)));
}

} // namespace
} // namespace playback::game

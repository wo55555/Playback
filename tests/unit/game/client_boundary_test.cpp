#include "playback/game/Client.h"

#include <chrono>
#include <future>
#include <thread>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(ClientBoundaryTest, StartupPublishesMeasurementsEvenWhenProbeFails) {
    fake::ScopedFakeContext ctx;
    CapabilitySnapshot      measured;
    measured.clientTick.available = true;
    fake::setCapabilities(ctx, measured);
    ASSERT_TRUE(isOk(client::probeStartup(ctx)));
    measured = client::capabilitySnapshot(ctx);
    EXPECT_GT(measured.revision, 0u);
    EXPECT_TRUE(measured.clientTick.available);
    EXPECT_FALSE(measured.worldLaunch.available);

    measured.worldLaunch.available = true;
    measured.clientTick            = {false, "2", "tick", "missing binding"};
    fake::setCapabilities(ctx, measured);
    fake::setProbeResult(ctx, makeError(ErrorCode::Failed, "2", "probe", "incomplete"));
    EXPECT_EQ(std::get<Error>(client::probeStartup(ctx)).code, ErrorCode::Failed);
    const auto failed = client::capabilitySnapshot(ctx);
    EXPECT_GT(failed.revision, measured.revision);
    EXPECT_TRUE(failed.worldLaunch.available);
    EXPECT_FALSE(failed.clientTick.available);
    EXPECT_EQ(failed.clientTick.reason, "missing binding");
}

TEST(ClientBoundaryTest, RefreshPrecedesSessionNotificationAndDetachClosesAllIngress) {
    std::vector<std::string> events;
    CapabilitySnapshot       notified;
    std::uint64_t            tick   = 0;
    std::uint32_t            packet = 0;
    WorldGuard               observed;
    fake::ScopedFakeContext  ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    IngressCallbacks callbacks;
    callbacks.onCapabilitiesChanged = [&](const CapabilitySnapshot& caps) {
        notified = caps;
        events.emplace_back("refresh");
    };
    callbacks.onClientTick = [&](const TickSample& sample) {
        tick = sample.tickIndex;
        events.emplace_back("tick");
    };
    callbacks.onPacket = [&](const PacketView& view) {
        packet = view.packetId;
        events.emplace_back("packet");
    };
    callbacks.onSessionChanged = [&](const SessionState& state) {
        observed = state.guard;
        events.emplace_back("session");
    };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    const auto revision = client::capabilitySnapshot(ctx).revision;
    ASSERT_TRUE(isOk(client::refreshCapabilities(ctx, RefreshReason::Manual)));
    EXPECT_EQ(notified.revision, revision + 1);
    EXPECT_EQ(notified.revision, client::capabilitySnapshot(ctx).revision);
    EXPECT_TRUE(notified.clientTick.available);
    SessionState session = client::sessionState(ctx);
    ++session.guard.sessionId;
    auto emitAll = [&] {
        fake::emitClientTick(ctx, {42});
        fake::emitPacket(ctx, {17});
        fake::emitSessionChanged(ctx, session);
    };
    emitAll();
    EXPECT_EQ(tick, 42u);
    EXPECT_EQ(packet, 17u);
    EXPECT_TRUE(observed == session.guard);
    EXPECT_TRUE(client::sessionState(ctx).guard == session.guard);
    const std::vector<std::string> expected{"refresh", "tick", "packet", "refresh", "session"};
    EXPECT_EQ(events, expected);
    EXPECT_EQ(std::get<Error>(client::releaseResources(ctx)).code, ErrorCode::Busy);
    EXPECT_TRUE(isOk(client::detachIngress(ctx)));
    EXPECT_TRUE(isOk(client::detachIngress(ctx)));
    emitAll();
    EXPECT_TRUE(isOk(client::refreshCapabilities(ctx, RefreshReason::Manual)));
    EXPECT_EQ(events, expected);
    EXPECT_TRUE(isOk(client::quiesceCallbacks(ctx)));
    EXPECT_TRUE(isOk(client::releaseResources(ctx)));
}

TEST(ClientBoundaryTest, ClientUpdatesAndSimulationTicksAreIndependent) {
    std::vector<ClientUpdateSample> updates;
    int                             ticks = 0;
    fake::ScopedFakeContext         ctx;
    const auto                      guard = fake::advanceWorldGuard(ctx, 1);
    IngressCallbacks                callbacks;
    callbacks.onClientUpdate = [&](const ClientUpdateSample& sample) { updates.push_back(sample); };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    fake::emitClientUpdate(ctx, {11});
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates.front().guard, guard);
    ASSERT_TRUE(isOk(client::detachIngress(ctx)));
    ASSERT_TRUE(isOk(client::quiesceCallbacks(ctx)));

    fake::setAllCapabilitiesAvailable(ctx, true);
    callbacks.onClientTick = [&](const TickSample&) { ++ticks; };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    fake::emitClientUpdate(ctx, {22, guard});
    fake::emitClientUpdate(ctx, {33, guard});
    EXPECT_EQ(ticks, 0);
    ASSERT_EQ(updates.size(), 3u);
    EXPECT_EQ(updates.back().steadyTimeNs, 33);
    fake::emitClientTick(ctx, {7});
    EXPECT_EQ(ticks, 1);
    EXPECT_EQ(updates.size(), 3u);
    ASSERT_TRUE(isOk(client::detachIngress(ctx)));
    EXPECT_TRUE(isOk(client::quiesceCallbacks(ctx)));
}

TEST(ClientBoundaryTest, CaptureControlsFilterPacketsFramesAndSoundsIndependently) {
    std::vector<std::string> events;
    fake::ScopedFakeContext  ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::RecordingInputs inputs;
    inputs.protocolVersion = 1234;
    fake::setRecordingInputs(ctx, inputs);
    EXPECT_EQ(system::protocolVersion(ctx), inputs.protocolVersion);
    IngressCallbacks callbacks;
    callbacks.onDimensionTransitionPending = [&](std::int32_t id) {
        EXPECT_EQ(id, 2);
        events.emplace_back("pending");
    };
    callbacks.onLocalViewFrame = [&](float alpha) {
        EXPECT_FLOAT_EQ(alpha, 0.25f);
        events.emplace_back("frame");
    };
    callbacks.onMemorySound = [&](const MemorySoundEvent& sound) {
        EXPECT_EQ(sound.soundName, "bell");
        EXPECT_EQ(std::string_view(sound.data, sound.size), std::string_view("a\0b", 3));
        EXPECT_TRUE(sound.is3D);
        events.emplace_back("sound");
    };
    callbacks.onPacket = [&](const PacketView& packet) {
        EXPECT_EQ(packet.serializationMode, 5u);
        EXPECT_TRUE(packet.synthetic);
        events.emplace_back("packet");
    };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    PacketView packet;
    packet.serializationMode = 5;
    packet.synthetic         = true;
    auto emit                = [&] {
        events.clear();
        fake::emitDimensionTransitionPending(ctx, 2);
        fake::emitLocalViewFrame(ctx, 0.25f);
        fake::emitMemorySound(ctx, {"bell", "a\0b", 3, true});
        fake::emitPacket(ctx, packet);
    };
    ASSERT_TRUE(isOk(client::setPacketCaptureEnabled(ctx, false)));
    emit();
    EXPECT_EQ(events, (std::vector<std::string>{"pending", "frame", "sound"}));
    ASSERT_TRUE(isOk(client::setPacketCaptureEnabled(ctx, true)));
    ASSERT_TRUE(isOk(client::setCapturePaused(ctx, true)));
    emit();
    EXPECT_EQ(events, (std::vector<std::string>{"pending", "packet"}));
    ASSERT_TRUE(isOk(client::setCapturePaused(ctx, false)));
    ASSERT_TRUE(isOk(client::setReplayIsolation(ctx, true)));
    emit();
    EXPECT_EQ(events, std::vector<std::string>{"pending"});
    ASSERT_TRUE(isOk(client::setReplayIsolation(ctx, false)));
    emit();
    EXPECT_EQ(events, (std::vector<std::string>{"pending", "frame", "sound", "packet"}));
    ASSERT_TRUE(isOk(client::detachIngress(ctx)));
    EXPECT_TRUE(isOk(client::quiesceCallbacks(ctx)));
}

TEST(ClientBoundaryTest, SessionNotificationPreservesRecordingIdentityAndDimensionRange) {
    SessionState            observed;
    fake::ScopedFakeContext ctx;
    IngressCallbacks        callbacks;
    callbacks.onSessionChanged = [&](const SessionState& state) { observed = state; };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    auto session = client::sessionState(ctx);
    ++session.guard.sessionId;
    session.inServer                           = true;
    session.worldName                          = "ridge";
    session.localPlayerUuid.emplace().bytes[7] = 42;
    session.localIdentityTrusted               = true;
    session.dimensionMinHeight                 = -32;
    session.dimensionMaxHeight                 = 128;
    session.dimensionName                      = "test:ridge";
    session.degradedDimensionRange             = true;
    fake::emitSessionChanged(ctx, session);
    for (const auto& state : {observed, client::sessionState(ctx)}) {
        EXPECT_TRUE(state.inServer);
        EXPECT_EQ(state.worldName, session.worldName);
        EXPECT_EQ(state.localPlayerUuid, session.localPlayerUuid);
        EXPECT_TRUE(state.localIdentityTrusted);
        EXPECT_EQ(state.dimensionMinHeight, session.dimensionMinHeight);
        EXPECT_EQ(state.dimensionMaxHeight, session.dimensionMaxHeight);
        EXPECT_EQ(state.dimensionName, session.dimensionName);
        EXPECT_TRUE(state.degradedDimensionRange);
    }
    ASSERT_TRUE(isOk(client::detachIngress(ctx)));
    EXPECT_TRUE(isOk(client::quiesceCallbacks(ctx)));
}

TEST(ClientBoundaryTest, StartupReopensSettledContextAndExpiresPriorGeneration) {
    fake::ScopedFakeContext ctx;
    ASSERT_TRUE(isOk(client::probeStartup(ctx)));
    const auto old = fake::advanceWorldGuard(ctx, 1);
    ASSERT_TRUE(system::isSettled(ctx));
    ASSERT_TRUE(isOk(client::releaseResources(ctx)));
    fake::setProbeResult(ctx, makeError(ErrorCode::Failed, "1", "probeStartup", "retry"));
    EXPECT_EQ(std::get<Error>(client::probeStartup(ctx)).code, ErrorCode::Failed);
    EXPECT_EQ(client::sessionState(ctx).guard.generation, old.generation);
    fake::setProbeResult(ctx, okStatus());
    ASSERT_TRUE(isOk(client::probeStartup(ctx)));
    const auto current = client::sessionState(ctx).guard;
    EXPECT_GT(current.generation, old.generation);
    const std::uint8_t data[]{9};
    auto send = [&](WorldGuard guard) { return client::sendPacketToClient(ctx, guard, 1, data, sizeof(data)); };
    EXPECT_EQ(std::get<Error>(send(old)).code, ErrorCode::StaleSession);
    EXPECT_TRUE(isOk(send(current)));
    EXPECT_EQ(fake::sentPacketCount(ctx), 1u);
}

TEST(ClientBoundaryTest, CallbackCannotWaitForItself) {
    Status                  result = okStatus();
    fake::ScopedFakeContext ctx;
    IngressCallbacks        callbacks;
    callbacks.onPacket = [&](const PacketView&) { result = client::quiesceCallbacks(ctx); };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    fake::emitPacket(ctx, {});
    EXPECT_EQ(std::get<Error>(result).code, ErrorCode::WrongThread);
    EXPECT_TRUE(isOk(client::detachIngress(ctx)));
    EXPECT_TRUE(isOk(client::quiesceCallbacks(ctx)));
}

TEST(ClientBoundaryTest, QuiescenceWaitsForInFlightPacketAfterDetach) {
    std::promise<void>      entered, waiting, returned;
    auto                    startWait     = waiting.get_future();
    auto                    finished      = returned.get_future();
    bool                    returnedEarly = false;
    fake::ScopedFakeContext ctx;
    IngressCallbacks        callbacks;
    callbacks.onPacket = [&](const PacketView&) {
        entered.set_value();
        startWait.wait();
        returnedEarly = finished.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready;
    };
    ASSERT_TRUE(isOk(client::installIngress(ctx, callbacks)));
    std::thread producer([&] { fake::emitPacket(ctx, {}); });
    const auto  admitted = entered.get_future().wait_for(std::chrono::seconds(2));
    const auto  detached = client::detachIngress(ctx);
    const auto  inFlight = fake::inFlightCallbackCount(ctx);
    waiting.set_value();
    const auto quiesced = client::quiesceCallbacks(ctx);
    returned.set_value();
    producer.join();
    EXPECT_EQ(admitted, std::future_status::ready);
    EXPECT_TRUE(isOk(detached));
    EXPECT_EQ(inFlight, 1u);
    EXPECT_FALSE(returnedEarly);
    EXPECT_TRUE(isOk(quiesced));
    EXPECT_EQ(fake::inFlightCallbackCount(ctx), 0u);
    EXPECT_TRUE(isOk(client::quiesceCallbacks(ctx)));
    EXPECT_TRUE(isOk(client::releaseResources(ctx)));
}

TEST(ClientBoundaryTest, OnlyCurrentGuardCanDeliverPackets) {
    fake::ScopedFakeContext ctx;
    const auto              guard = fake::advanceWorldGuard(ctx, 1);
    const std::uint8_t      bytes[]{2, 3};
    auto                    send = [&] { return client::sendPacketToClient(ctx, guard, 7, bytes, sizeof(bytes)); };
    ASSERT_TRUE(isOk(send()));
    EXPECT_EQ(fake::sentPacketCount(ctx), 1u);
    fake::advanceWorldGuard(ctx, 1);
    EXPECT_EQ(std::get<Error>(send()).code, ErrorCode::StaleSession);
    EXPECT_EQ(fake::sentPacketCount(ctx), 1u);
}

TEST(ClientBoundaryTest, ReplayIsolationAndSimulationControlsStayIndependent) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    ASSERT_TRUE(isOk(client::setReplayIsolationState(ctx, {true, false, true})));
    const auto joining = fake::replayState(ctx).isolation;
    EXPECT_TRUE(joining.active);
    EXPECT_FALSE(joining.joined);
    EXPECT_TRUE(joining.suppressServerSubTick);
    EXPECT_TRUE(fake::recordingState(ctx).replayIsolation);
    ASSERT_TRUE(isOk(client::setReplayIsolationState(ctx, {true, true, false})));
    ASSERT_TRUE(isOk(client::setSimulationPaused(ctx, true)));
    ASSERT_TRUE(isOk(client::setSimulationTimeScale(ctx, 0.25f)));
    EXPECT_EQ(std::get<Error>(client::setSimulationTimeScale(ctx, -1.0f)).code, ErrorCode::InvalidArgument);
    ASSERT_TRUE(isOk(client::setExportTimelineActive(ctx, true)));
    const auto state = fake::replayState(ctx);
    EXPECT_TRUE(state.isolation.active);
    EXPECT_TRUE(state.isolation.joined);
    EXPECT_FALSE(state.isolation.suppressServerSubTick);
    EXPECT_TRUE(state.simulationPaused);
    EXPECT_FLOAT_EQ(state.simulationTimeScale, 0.25f);
    EXPECT_FALSE(state.levelSimPaused);
    EXPECT_TRUE(state.exportTimelineActive);
    ASSERT_TRUE(isOk(client::setLevelSimPaused(ctx, true)));
    ASSERT_TRUE(isOk(client::setSimulationPaused(ctx, false)));
    EXPECT_TRUE(fake::replayState(ctx).levelSimPaused);
    EXPECT_FALSE(fake::replayState(ctx).simulationPaused);
    fake::setAllCapabilitiesAvailable(ctx, false);
    ASSERT_TRUE(isOk(client::setReplayIsolationState(ctx, {})));
    ASSERT_TRUE(isOk(client::setLevelSimPaused(ctx, false)));
    ASSERT_TRUE(isOk(client::setSimulationTimeScale(ctx, 1.0f)));
    ASSERT_TRUE(isOk(client::setExportTimelineActive(ctx, false)));
    EXPECT_FALSE(fake::recordingState(ctx).replayIsolation);
    EXPECT_FALSE(fake::replayState(ctx).exportTimelineActive);
}

TEST(ClientBoundaryTest, TakingSubChunkRequestsTransfersOnlyThePendingBatch) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const std::string payload("a\0b", 3);
    fake::pushSubChunkRequest(ctx, payload);
    fake::pushSubChunkRequest(ctx, "second");
    fake::failNextReplayCall(ctx, "takeSubChunkRequests", ErrorCode::Busy);
    EXPECT_EQ(std::get<Error>(client::takeSubChunkRequests(ctx)).code, ErrorCode::Busy);
    const auto batch = std::get<SubChunkRequestBatch>(client::takeSubChunkRequests(ctx));
    const auto empty = std::get<SubChunkRequestBatch>(client::takeSubChunkRequests(ctx));
    EXPECT_EQ(empty.totalCount, 0u);
    EXPECT_TRUE(empty.payloads.empty());
    fake::pushSubChunkRequest(ctx, "next");
    const auto next = std::get<SubChunkRequestBatch>(client::takeSubChunkRequests(ctx));
    EXPECT_EQ(next.totalCount, 1u);
    EXPECT_EQ(next.payloads, std::vector<std::string>{"next"});
    EXPECT_EQ(batch.totalCount, 2u);
    EXPECT_EQ(batch.payloads, (std::vector<std::string>{payload, "second"}));
}

TEST(ClientBoundaryTest, PacketReplayTracesOnlyAcceptedOwnedBytes) {
    fake::ScopedFakeContext ctx;
    const auto              stale = fake::advanceWorldGuard(ctx, 1);
    const auto              guard = fake::advanceWorldGuard(ctx, 1);
    std::uint8_t            bytes[]{65, 0, 66};
    auto send = [&](WorldGuard target) { return client::sendPacketToClient(ctx, target, 37, bytes, sizeof(bytes)); };
    fake::setAllCapabilitiesAvailable(ctx, true);
    auto caps                   = client::capabilitySnapshot(ctx);
    caps.packetReplay.available = false;
    fake::setCapabilities(ctx, caps);
    EXPECT_EQ(std::get<Error>(send(guard)).code, ErrorCode::Unavailable);
    caps.packetReplay.available = true;
    fake::setCapabilities(ctx, caps);
    EXPECT_EQ(std::get<Error>(send(stale)).code, ErrorCode::StaleSession);
    ASSERT_TRUE(isOk(send(guard)));
    bytes[0]        = 0;
    const auto sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().guard, guard);
    EXPECT_EQ(sent.front().packetId, 37u);
    EXPECT_EQ(sent.front().payload, std::string("A\0B", 3));
    EXPECT_EQ(fake::sentPacketCount(ctx), 1u);
}

TEST(ClientBoundaryTest, ReplayArchiveReportsMountFailuresAndWorldLocation) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    StoragePaths paths;
    paths.worldsRoot = "storage/worlds";
    fake::setStoragePaths(ctx, paths);
    EXPECT_EQ(std::get<StoragePaths>(system::storagePaths(ctx)).worldsRoot, paths.worldsRoot);
    auto session      = client::sessionState(ctx);
    session.levelId   = "replay-level";
    session.leaveDone = true;
    fake::setSessionState(ctx, session);
    EXPECT_EQ(client::sessionState(ctx).levelId, session.levelId);
    EXPECT_TRUE(client::sessionState(ctx).leaveDone);
    fake::setReplayResourcePackStatus(ctx, {true, false, false, 1, 1, "missing pack"});
    const auto failure = std::get<Error>(system::mountReplayArchivePacks(ctx, "partial.zip"));
    EXPECT_EQ(failure.code, ErrorCode::Failed);
    EXPECT_EQ(failure.reason, "missing pack");
    const auto partial = system::replayResourcePackStatus(ctx);
    EXPECT_FALSE(partial.loaded);
    EXPECT_EQ(partial.failedCount, 1u);
    EXPECT_EQ(partial.error, failure.reason);
    fake::setReplayResourcePackStatus(ctx, {true, false, true, 2, 0, {}});
    ASSERT_TRUE(isOk(system::mountReplayArchivePacks(ctx, "complete.zip")));
    EXPECT_EQ(fake::replayState(ctx).archivePath, "complete.zip");
    const auto mounted = system::replayResourcePackStatus(ctx);
    EXPECT_TRUE(mounted.hasServerPacks);
    EXPECT_FALSE(mounted.disabledByUser);
    EXPECT_TRUE(mounted.loaded);
    EXPECT_EQ(mounted.mountedCount, 2u);
    EXPECT_EQ(mounted.failedCount, 0u);
    EXPECT_TRUE(mounted.error.empty());
}

} // namespace
} // namespace playback::game

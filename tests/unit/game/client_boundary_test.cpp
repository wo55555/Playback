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

} // namespace
} // namespace playback::game

#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/core/events/GameBus.h"
#include "playback/core/events/HotPathCapabilityTracker.h"
#include "playback/core/events/LifecycleBus.h"
#include "playback/core/events/Subscription.h"

#include "testing/test_framework.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace playback::core::events {
namespace {

template <class T>
concept CanMutateBus = requires(T& bus) { bus.clear(); }
    || requires(T& bus) { bus.publishSessionChanged({}); }
    || requires(T& bus) { bus.publishCapabilitiesChanged({}); }
    || requires(T& bus) { bus.publishDimensionPending(0); }
    || requires(T& bus) { bus.publishTick({}); }
    || requires(T& bus) { bus.publishClientUpdate({}); }
    || requires(T& bus) { bus.publishPacket({}); }
    || requires(T& bus) { bus.publishLocalViewSample(0.f); }
    || requires(T& bus) { bus.publishMemorySound({}); };

static_assert(CanMutateBus<GameBus> && CanMutateBus<LifecycleBus>);
static_assert(!CanMutateBus<GameBusView> && !CanMutateBus<LifecycleBusView>);
static_assert(!std::is_copy_constructible_v<Subscription> && !std::is_copy_assignable_v<Subscription>);
static_assert(std::is_nothrow_move_constructible_v<Subscription> && std::is_nothrow_move_assignable_v<Subscription>);

TEST(EventsContractTest, LifecycleViewReceivesOnlySubscribedEvents) {
    LifecycleBus bus;
    LifecycleBusView const view(bus);
    std::vector<int> calls;
    auto session = view.subscribeSessionChanged([&](game::SessionState const& state) {
        EXPECT_EQ(state.guard.sessionId, 17u);
        calls.push_back(1);
    });
    auto caps = view.subscribeCapabilitiesChanged([&](game::CapabilityReport const& report) {
        EXPECT_EQ(report.revision, 21u);
        calls.push_back(2);
    });
    auto pending = view.subscribeDimensionPending([&](std::int32_t dimension) {
        EXPECT_EQ(dimension, -2);
        calls.push_back(3);
    });
    EXPECT_EQ(view.subscriberCount(), 3u);
    game::SessionState state{};
    state.guard = {1, 17, 0};
    game::CapabilityReport report{};
    report.revision = 21;
    bus.publishSessionChanged(state);
    bus.publishCapabilitiesChanged(report);
    bus.publishDimensionPending(-2);
    EXPECT_EQ(calls, (std::vector<int>{1, 2, 3}));
    bus.clear();
    EXPECT_FALSE(session.active());
    EXPECT_FALSE(caps.active());
    EXPECT_FALSE(pending.active());
    EXPECT_EQ(view.subscriberCount(), 0u);
    bus.publishDimensionPending(-2);
    EXPECT_EQ(calls.size(), 3u);
}

TEST(EventsContractTest, GameViewForwardsAllChannelsAndClearRetiresHandles) {
    GameBus bus;
    GameBusView const view(bus);
    std::vector<std::string> seen;
    auto tick = view.subscribeTick([&](game::TickSample const& sample) {
        seen.push_back(std::to_string(sample.tickIndex));
    });
    auto update = view.subscribeClientUpdate([&](game::ClientUpdateSample const& sample) {
        seen.push_back(std::to_string(sample.steadyTimeNs));
    });
    auto packet = view.subscribePacket([&](game::PacketView const& value) { seen.emplace_back(value.payload); });
    auto local = view.subscribeLocalViewSample([&](float delta) {
        EXPECT_FLOAT_EQ(delta, 0.25f);
        seen.emplace_back("view");
    });
    auto sound = view.subscribeMemorySound([&](game::MemorySoundEvent const& value) {
        seen.emplace_back(value.soundName);
    });
    EXPECT_EQ(view.subscriberCount(), 5u);
    bus.publishTick({.tickIndex = 12, .offlineTick = {}});
    bus.publishClientUpdate({.steadyTimeNs = 34});
    bus.publishPacket({.payload = "packet", .serializationMode = {}});
    bus.publishLocalViewSample(0.25f);
    bus.publishMemorySound({.soundName = "sound", .bytes = {}});
    EXPECT_EQ(seen, (std::vector<std::string>{"12", "34", "packet", "view", "sound"}));
    bus.clear();
    EXPECT_EQ(view.subscriberCount(), 0u);
    EXPECT_FALSE(tick || update || packet || local || sound);
    bus.publishTick({});
    EXPECT_EQ(seen.size(), 5u);
}

TEST(EventsContractTest, SubscriptionMovesTransferSoleOwnershipAndResetIsIdempotent) {
    GameBus bus;
    int calls = 0;
    {
        auto first = bus.subscribeTick([&](auto const&) { ++calls; });
        auto moved = std::move(first);
        EXPECT_FALSE(first.active());
        EXPECT_TRUE(moved.active());
        auto owner = bus.subscribeTick([&](auto const&) { calls += 100; });
        owner = std::move(moved);
        EXPECT_FALSE(moved.active());
        EXPECT_TRUE(owner.active());
        EXPECT_EQ(bus.subscriberCount(), 1u);
        bus.publishTick({});
    }
    EXPECT_EQ(bus.subscriberCount(), 0u);
    auto token = bus.subscribeTick([&](auto const&) { ++calls; });
    token.reset();
    token.reset();
    EXPECT_FALSE(token.active());
    bus.publishTick({});
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(EventsContractTest, DetachedCallbacksRemainUntilClearAndTokensCanOutliveBus) {
    Subscription survivor;
    int calls = 0;
    {
        LifecycleBus bus;
        auto detached = bus.subscribeDimensionPending([&](int) { ++calls; });
        detached.detach();
        EXPECT_FALSE(detached.active());
        detached.reset();
        EXPECT_EQ(bus.subscriberCount(), 1u);
        bus.publishDimensionPending(1);
        bus.clear();
        bus.publishDimensionPending(2);
        EXPECT_EQ(calls, 1);
        survivor = bus.subscribeDimensionPending([&](int) { ++calls; });
        EXPECT_TRUE(survivor.active());
    }
    EXPECT_FALSE(survivor.active());
    survivor.reset();
    EXPECT_FALSE(survivor.active());
}

TEST(EventsContractTest, ReentrantChangesRetirePendingCallbacksAndDeferNewOnes) {
    GameBus bus;
    GameBusView const view(bus);
    Subscription first, pending, replacement;
    std::vector<int> calls;
    first = view.subscribeTick([&](auto const&) {
        calls.push_back(1);
        first.reset();
        pending.reset();
        replacement = view.subscribeTick([&](auto const&) {
            calls.push_back(3);
            bus.clear();
        });
    });
    pending = view.subscribeTick([&](auto const&) { calls.push_back(2); });
    bus.publishTick({});
    EXPECT_EQ(calls, std::vector<int>{1});
    EXPECT_EQ(view.subscriberCount(), 1u);
    auto last = view.subscribeTick([&](auto const&) { calls.push_back(4); });
    bus.publishTick({});
    EXPECT_EQ(calls, (std::vector<int>{1, 3}));
    EXPECT_FALSE(replacement.active());
    EXPECT_FALSE(last.active());
    EXPECT_EQ(view.subscriberCount(), 0u);
}

// Require lock-free storage for the fast path. Snapshot reads can retry under contention.
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(noexcept(std::declval<HotPathCapabilityTracker const&>().has(game::CapBit::ClientTick)));
static_assert(noexcept(std::declval<HotPathCapabilityTracker const&>().bits()));
static_assert(noexcept(std::declval<HotPathCapabilityTracker&>().invalidate()));

TEST(HotPathContractTest, FastReadsTrackEveryBitAndIgnoreInvalidIndices) {
    HotPathCapabilityTracker tracker;
    EXPECT_EQ(tracker.bits(), game::CapabilityBits{});
    constexpr auto count = static_cast<unsigned>(game::CapBit::Count);
    for (unsigned i = 0; i < count; ++i) {
        game::CapabilityBits const bits{std::uint64_t{1} << i, (std::uint64_t{1} << 40) + i};
        ASSERT_TRUE(tracker.update(bits));
        EXPECT_EQ(tracker.bits(), bits);
        EXPECT_EQ(tracker.revision(), bits.revision);
        for (unsigned j = 0; j < count; ++j) {
            EXPECT_EQ(tracker.has(static_cast<game::CapBit>(j)), i == j);
        }
        EXPECT_FALSE(tracker.has(game::CapBit::Count));
        EXPECT_FALSE(tracker.has(static_cast<game::CapBit>(255)));
    }
}

TEST(HotPathContractTest, PublishDeduplicatesMaskAndRevisionBeforeReentrantDelivery) {
    LifecycleBus bus;
    LifecycleBusView const view(bus);
    HotPathCapabilityTracker tracker;
    std::vector<game::CapabilityBits> seen;
    auto token = view.subscribeCapabilitiesChanged([&](game::CapabilityReport const& report) {
        auto const bits = game::capabilityBitsOf(report);
        seen.push_back(bits);
        EXPECT_EQ(tracker.bits(), bits);
        EXPECT_EQ(tracker.has(game::CapBit::PacketCapture), report.packetCapture.available);
        if (seen.size() == 1) EXPECT_FALSE(tracker.syncAndPublish(bits, bus, report));
    });
    game::CapabilityReport report;
    auto sync = [&] { return tracker.syncAndPublish(game::capabilityBitsOf(report), bus, report); };
    EXPECT_TRUE(sync());
    EXPECT_FALSE(sync());
    report.packetCapture.available = true;
    EXPECT_TRUE(sync());
    EXPECT_FALSE(sync());
    ++report.revision;
    EXPECT_TRUE(sync());
    EXPECT_FALSE(sync());
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_EQ(seen[0], game::CapabilityBits{});
    EXPECT_TRUE(seen[1].has(game::CapBit::PacketCapture));
    EXPECT_EQ(seen[1].revision, 0u);
    EXPECT_EQ(seen[2].revision, 1u);
    EXPECT_TRUE(token.active());
}

TEST(HotPathContractTest, ReentrantInvalidationBlocksUpdatesUntilReset) {
    LifecycleBus bus;
    HotPathCapabilityTracker tracker;
    game::CapabilityReport report;
    report.revision = 17;
    report.clientTick.available = true;
    auto const bits = game::capabilityBitsOf(report);
    int calls = 0;
    Subscription token, next;
    token = bus.subscribeCapabilitiesChanged([&](auto const&) {
        ++calls;
        EXPECT_TRUE(tracker.has(game::CapBit::ClientTick));
        tracker.invalidate();
        token.reset();
        next = bus.subscribeCapabilitiesChanged([&](auto const&) {
            ++calls;
            bus.clear();
        });
    });
    ASSERT_TRUE(tracker.syncAndPublish(bits, bus, report));
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(tracker.has(game::CapBit::ClientTick));
    EXPECT_EQ(tracker.bits(), game::CapabilityBits{});
    EXPECT_EQ(tracker.revision(), 0u);
    EXPECT_FALSE(tracker.update({}));
    EXPECT_FALSE(tracker.syncAndPublish(bits, bus, report));
    EXPECT_EQ(calls, 1);
    tracker.reset();
    EXPECT_EQ(tracker.bits(), game::CapabilityBits{});
    ASSERT_TRUE(tracker.syncAndPublish(bits, bus, report));
    EXPECT_EQ(tracker.bits(), bits);
    EXPECT_EQ(calls, 2);
    EXPECT_FALSE(next.active());
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

} // namespace
} // namespace playback::core::events

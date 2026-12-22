#include "playback/Playback.h"
#include "playback/core/events/GameBus.h"
#include "playback/core/events/HotPathCapabilityTracker.h"
#include "playback/core/events/LifecycleBus.h"
#include "playback/core/events/Subscription.h"

#include <atomic>
#include <barrier>
#include <cstdint>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#include "fakes/FakeGame.h"
#include "playback/utils/PathUtf8.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::core::events {
namespace {

static_assert(!std::is_copy_constructible_v<Subscription> && !std::is_copy_assignable_v<Subscription>);

template <class T>
concept CanMutateBus = requires(T& bus) { bus.clear(); }
                    || requires(T& bus) { bus.publishSessionChanged(game::SessionState{}); }
                    || requires(T& bus) { bus.publishCapabilitiesChanged(game::CapabilitySnapshot{}); }
                    || requires(T& bus) { bus.publishDimensionPending(0); }
                    || requires(T& bus) { bus.publishTick(game::TickSample{}); }
                    || requires(T& bus) { bus.publishClientUpdate(game::ClientUpdateSample{}); }
                    || requires(T& bus) { bus.publishPacket(game::PacketView{}); }
                    || requires(T& bus) { bus.publishLocalViewSample(0.0f); }
                    || requires(T& bus) { bus.publishMemorySound(game::MemorySoundEvent{}); };

static_assert(!CanMutateBus<LifecycleBusView> && !CanMutateBus<GameBusView>);
static_assert(std::is_same_v<decltype(std::declval<Playback&>().lifecycleEvents()), LifecycleBusView>);
static_assert(std::is_same_v<decltype(std::declval<Playback&>().gameEvents()), GameBusView>);

TEST(EventSubscription, MovesTransferOwnershipAndAssignmentReleasesPreviousSlot) {
    GameBus bus;
    int     calls = 0;
    EXPECT_FALSE(bus.subscribeTick(nullptr));
    EXPECT_EQ(bus.subscriberCount(), 0u);

    auto source = bus.subscribeTick([&](auto const&) { ++calls; });
    Subscription moved(std::move(source));
    EXPECT_FALSE(source.active());
    EXPECT_TRUE(moved);
    auto target = bus.subscribeTick([&](auto const&) { calls += 10; });
    EXPECT_EQ(bus.subscriberCount(), 2u);
    target = std::move(moved);
    EXPECT_FALSE(moved);
    EXPECT_EQ(bus.subscriberCount(), 1u);
    auto& alias = target;
    target      = std::move(alias);
    EXPECT_TRUE(target.active());
    bus.publishTick({});
    EXPECT_EQ(calls, 1);

    target.reset();
    target.reset();
    EXPECT_FALSE(target);
    bus.publishTick({});
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(EventSubscription, DetachSkipsUnsubscribeAndLeavesLiveChannelUntouched) {
    bool unsubscribed = false;
    {
        Subscription token([&] { unsubscribed = true; });
        token.detach();
        EXPECT_FALSE(token);
    }
    EXPECT_FALSE(unsubscribed);

    GameBus bus;
    int calls = 0;
    std::barrier<> paused(2);
    auto first = bus.subscribeTick([&](auto const&) {
        paused.arrive_and_wait();
        paused.arrive_and_wait();
    });
    auto second = bus.subscribeTick([&](auto const&) { ++calls; });
    std::thread publisher([&] { bus.publishTick({}); });
    paused.arrive_and_wait();
    second.detach();
    second.reset();
    paused.arrive_and_wait();
    publisher.join();
    EXPECT_FALSE(second);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(bus.subscriberCount(), 2u);
    first.reset();
    bus.publishTick({});
    EXPECT_EQ(calls, 2);
}

TEST(EventSubscription, EitherLifetimeCanEndFirst) {
    Subscription survivor;
    {
        LifecycleBus bus;
        EXPECT_FALSE(bus.subscribeDimensionPending(nullptr));
        survivor = bus.subscribeDimensionPending([](std::int32_t) {});
        {
            auto scoped = bus.subscribeSessionChanged([](auto const&) {});
            EXPECT_EQ(bus.subscriberCount(), 2u);
        }
        EXPECT_EQ(bus.subscriberCount(), 1u);
        EXPECT_TRUE(survivor);
    }
    EXPECT_FALSE(survivor.active());
}

TEST(LifecycleBus, DispatchesEachChannelInSubscriptionOrderUntilCleared) {
    LifecycleBus bus;
    LifecycleBusView const view{bus};
    std::string  order;
    auto session = view.subscribeSessionChanged([&](auto const& v) {
        EXPECT_EQ(v.connectionId, 42u);
        order += 's';
    });
    auto caps = view.subscribeCapabilitiesChanged([&](auto const& v) {
        EXPECT_EQ(v.revision, 7u);
        order += 'c';
    });
    auto dimension = view.subscribeDimensionPending([&](std::int32_t v) {
        EXPECT_EQ(v, -2);
        order += 'd';
    });
    auto second = bus.subscribeSessionChanged([&](auto const&) { order += 'S'; });
    EXPECT_EQ(view.subscriberCount(), 4u);
    auto publish = [&] {
        game::SessionState state{};
        state.connectionId = 42;
        game::CapabilitySnapshot snapshot{};
        snapshot.revision = 7;
        bus.publishSessionChanged(state);
        bus.publishCapabilitiesChanged(snapshot);
        bus.publishDimensionPending(-2);
    };
    publish();
    EXPECT_EQ(order, "sScd");
    bus.clear();
    EXPECT_EQ(bus.subscriberCount(), 0u);
    EXPECT_FALSE(session || caps || dimension || second);
    publish();
    EXPECT_EQ(order, "sScd");
}

TEST(GameBus, DispatchesEachChannelInSubscriptionOrderUntilCleared) {
    GameBus     bus;
    GameBusView const view{bus};
    std::string order;
    auto tick = view.subscribeTick([&](auto const& v) {
        EXPECT_EQ(v.tickIndex, 8u);
        order += 't';
    });
    auto update = view.subscribeClientUpdate([&](auto const& v) {
        EXPECT_EQ(v.steadyTimeNs, 91);
        order += 'u';
    });
    auto packet = view.subscribePacket([&](auto const& v) {
        EXPECT_EQ(v.payload, "data");
        order += 'p';
    });
    auto second = bus.subscribePacket([&](auto const&) { order += 'P'; });
    auto sample = view.subscribeLocalViewSample([&](float v) {
        EXPECT_FLOAT_EQ(v, 0.25f);
        order += 'v';
    });
    auto sound = view.subscribeMemorySound([&](auto const& v) {
        EXPECT_EQ(v.soundName, "bell");
        order += 's';
    });
    EXPECT_EQ(view.subscriberCount(), 6u);
    auto publish = [&] {
        game::TickSample tickSample{};
        tickSample.tickIndex = 8;
        game::PacketView packetView{};
        packetView.payload = "data";
        game::MemorySoundEvent event{};
        event.soundName = "bell";
        bus.publishTick(tickSample);
        bus.publishClientUpdate({.steadyTimeNs = 91});
        bus.publishPacket(packetView);
        bus.publishLocalViewSample(0.25f);
        bus.publishMemorySound(event);
    };
    publish();
    EXPECT_EQ(order, "tupPvs");
    bus.clear();
    EXPECT_EQ(bus.subscriberCount(), 0u);
    EXPECT_FALSE(tick || update || packet || second || sample || sound);
    publish();
    EXPECT_EQ(order, "tupPvs");
}

template <class Subscribe, class Publish>
void checkReentrantDispatch(Subscribe subscribe, Publish publish) {
    std::string  order;
    Subscription first, sibling, added;
    first = subscribe([&](auto const&) {
        order += 'a';
        sibling.reset();
        added = subscribe([&](auto const&) { order += 'c'; });
        first.reset();
    });
    sibling = subscribe([&](auto const&) { order += 'b'; });
    publish();
    EXPECT_EQ(order, "a");
    publish();
    EXPECT_EQ(order, "ac");
}

TEST(LifecycleBus, RemovingSiblingIsImmediateAndAddingSubscriberWaitsForNextPublish) {
    LifecycleBus bus;
    checkReentrantDispatch(
        [&](auto callback) { return bus.subscribeDimensionPending(callback); },
        [&] { bus.publishDimensionPending(1); }
    );
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(GameBus, RemovingSiblingIsImmediateAndAddingSubscriberWaitsForNextPublish) {
    GameBus bus;
    checkReentrantDispatch([&](auto callback) { return bus.subscribeTick(callback); }, [&] { bus.publishTick({}); });
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(LifecycleBus, ClearDuringPublishSuppressesRemainingSubscribers) {
    LifecycleBus bus;
    int calls = 0;
    auto first = bus.subscribeSessionChanged([&](auto const&) {
        ++calls;
        bus.clear();
    });
    auto next = bus.subscribeSessionChanged([&](auto const&) { ++calls; });
    bus.publishSessionChanged({});
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(first || next);
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(GameBus, ClearDuringPublishSuppressesRemainingSubscribers) {
    GameBus bus;
    int calls = 0;
    auto first = bus.subscribeTick([&](auto const&) {
        ++calls;
        bus.clear();
    });
    auto next = bus.subscribeTick([&](auto const&) { ++calls; });
    bus.publishTick({});
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(first || next);
    EXPECT_EQ(bus.subscriberCount(), 0u);
}

TEST(PlaybackEvents, BroadcastsStartupAndDiagnosticChangesUntilAbruptExitDuringDispatch) {
    using playback::core::util::pathToUtf8;
    playback::testing::ScopedTempDir files;
    game::fake::ScopedFakeContext context;
    auto& ctx = *context;
    game::fake::setStoragePaths(ctx, {pathToUtf8(files.path()), pathToUtf8(files.child("replays")),
                                      pathToUtf8(files.child("cache")), pathToUtf8(files.child("config")),
                                      pathToUtf8(files.child("worlds")), pathToUtf8(files.child("exports"))});
    game::fake::setAllCapabilitiesAvailable(ctx, true, "initial");
    auto session = game::client::sessionState(ctx);
    session.connectionId = 42;
    game::fake::setSessionState(ctx, session);
    auto caps = game::client::capabilities(ctx);
    auto const bits = game::client::capabilityBits(ctx);
    Playback app{ctx};
    std::string order;
    auto diagnostics = app.lifecycleEvents().subscribeCapabilitiesChanged([&](auto const& value) {
        order += 'c';
        EXPECT_TRUE(app.capabilityTracker().bits() == bits);
        EXPECT_EQ(value.packetCapture.reason, caps.packetCapture.reason);
        if (value.packetCapture.reason == "exit") app.releaseForAbruptExit();
    });
    auto sessions = app.lifecycleEvents().subscribeSessionChanged([&](auto const& value) {
        order += 's';
        EXPECT_EQ(value.connectionId, 42u);
        EXPECT_TRUE(app.featureHost().isEnabled("packet_capture"));
    });
    auto ticks = app.gameEvents().subscribeTick([&](auto const&) { order += 't'; });
    ASSERT_TRUE(game::isOk(app.start()));
    auto const lifecycleCount = app.lifecycleEvents().subscriberCount();
    auto const gameCount = app.gameEvents().subscriberCount();
    EXPECT_EQ(order, "cs");
    caps.packetCapture.reason = "updated";
    game::fake::emitCapabilitiesChanged(ctx, caps);
    EXPECT_EQ(order, "csc");
    EXPECT_TRUE(app.capabilityTracker().bits() == bits);
    ASSERT_TRUE(app.featureHost().find("packet_capture").has_value());
    EXPECT_EQ(app.featureHost().find("packet_capture")->detail, "updated");

    caps.packetCapture.reason = "exit";
    game::fake::emitCapabilitiesChanged(ctx, caps);
    EXPECT_TRUE(app.isStopping());
    EXPECT_TRUE(app.capabilityTracker().bits() == game::CapabilityBits{});
    EXPECT_EQ(app.lifecycleEvents().subscriberCount(), lifecycleCount);
    EXPECT_EQ(app.gameEvents().subscriberCount(), gameCount);
    ASSERT_TRUE(app.featureHost().find("packet_capture").has_value());
    EXPECT_EQ(app.featureHost().find("packet_capture")->detail, "updated");
    game::fake::emitClientTick(ctx, {});
    game::fake::emitSessionChanged(ctx, session);
    game::fake::emitCapabilitiesChanged(ctx, caps);
    EXPECT_EQ(order, "cscc");
    EXPECT_TRUE(app.capabilityTracker().bits() == game::CapabilityBits{});
}

TEST(PlaybackEvents, AbruptExitClosesAdmissionWhileCapabilityDispatchIsInFlight) {
    using playback::core::util::pathToUtf8;
    playback::testing::ScopedTempDir files;
    game::fake::ScopedFakeContext context;
    auto& ctx = *context;
    game::fake::setStoragePaths(ctx, {pathToUtf8(files.path()), pathToUtf8(files.child("replays")),
                                      pathToUtf8(files.child("cache")), pathToUtf8(files.child("config")),
                                      pathToUtf8(files.child("worlds")), pathToUtf8(files.child("exports"))});
    game::fake::setAllCapabilitiesAvailable(ctx, true, "initial");
    Playback app{ctx};
    ASSERT_TRUE(game::isOk(app.start()));
    auto caps = game::client::capabilities(ctx);
    ++caps.revision;
    std::barrier<> paused(2);
    int calls = 0;
    auto listener = app.lifecycleEvents().subscribeCapabilitiesChanged([&](auto const&) {
        if (++calls != 1) return;
        paused.arrive_and_wait();
        paused.arrive_and_wait();
    });
    std::thread publisher([&] {
        game::fake::emitCapabilitiesChanged(ctx, caps);
        ++caps.revision;
        game::fake::emitCapabilitiesChanged(ctx, caps);
    });
    paused.arrive_and_wait();
    app.releaseForAbruptExit();
    paused.arrive_and_wait();
    publisher.join();
    EXPECT_TRUE(app.state() == LifecycleState::Stopped);
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(app.capabilityTracker().bits() == game::CapabilityBits{});
    EXPECT_EQ(app.capabilityTracker().revision(), 0u);
}

TEST(HotPathCapabilityTracker, InvalidationRejectsLateWritesUntilReset) {
    HotPathCapabilityTracker tracker;
    game::CapabilityBits bits{};
    bits.set(game::CapBit::ClientTick, true);
    bits.revision = 8;
    ASSERT_TRUE(tracker.update(bits));
    tracker.invalidate();
    EXPECT_FALSE(tracker.has(game::CapBit::ClientTick));
    EXPECT_TRUE(tracker.bits() == game::CapabilityBits{});
    EXPECT_EQ(tracker.revision(), 0u);
    ++bits.revision;
    EXPECT_FALSE(tracker.update(bits));
    EXPECT_TRUE(tracker.bits() == game::CapabilityBits{});
    tracker.reset();
    EXPECT_TRUE(tracker.update({}));
    EXPECT_TRUE(tracker.update(bits));
    EXPECT_TRUE(tracker.bits() == bits);
}

TEST(HotPathCapabilityTracker, DetectsMaskAndRevisionChangesIndependently) {
    HotPathCapabilityTracker tracker;
    game::CapabilityBits     bits{};
    EXPECT_TRUE(tracker.bits() == bits);
    EXPECT_TRUE(tracker.update(bits));
    EXPECT_FALSE(tracker.update(bits));
    bits.revision = 5;
    bits.set(game::CapBit::ClientTick, true);
    EXPECT_TRUE(tracker.update(bits));
    EXPECT_FALSE(tracker.update(bits));
    EXPECT_TRUE(tracker.has(game::CapBit::ClientTick));
    EXPECT_FALSE(tracker.has(game::CapBit::ParticleAging));
    bits.set(game::CapBit::ParticleAging, true);
    EXPECT_TRUE(tracker.update(bits));
    EXPECT_TRUE(tracker.has(game::CapBit::ParticleAging));
    EXPECT_FALSE(tracker.has(game::CapBit::Count));
    ++bits.revision;
    EXPECT_TRUE(tracker.update(bits));
    EXPECT_EQ(tracker.revision(), 6u);
    EXPECT_TRUE(tracker.bits() == bits);
    tracker.reset();
    EXPECT_TRUE(tracker.bits() == game::CapabilityBits{});
    EXPECT_EQ(tracker.revision(), 0u);
    EXPECT_FALSE(tracker.has(game::CapBit::ClientTick));
    EXPECT_TRUE(tracker.update({}));
}

TEST(HotPathCapabilityTracker, PublishesOnlyTransitionsAfterUpdatingBits) {
    HotPathCapabilityTracker tracker;
    LifecycleBus             bus;
    game::CapabilitySnapshot snapshot{};
    snapshot.revision = 1;
    int calls = 0;
    auto subscription = bus.subscribeCapabilitiesChanged([&](auto const& value) {
        ++calls;
        EXPECT_EQ(value.revision, snapshot.revision);
        EXPECT_EQ(value.packetCapture.available, snapshot.packetCapture.available);
        EXPECT_TRUE(tracker.bits() == game::capabilityBitsOf(value));
    });
    auto sync = [&] { return tracker.syncAndPublish(game::capabilityBitsOf(snapshot), bus, snapshot); };
    EXPECT_TRUE(sync());
    EXPECT_FALSE(sync());
    EXPECT_EQ(calls, 1);
    snapshot.packetCapture.available = true;
    EXPECT_TRUE(sync());
    EXPECT_FALSE(sync());
    EXPECT_EQ(calls, 2);
    ++snapshot.revision;
    EXPECT_TRUE(sync());
    EXPECT_FALSE(sync());
    EXPECT_EQ(calls, 3);
}

TEST(GameBus, ConcurrentDispatchAndSubscriptionChurnReadCoherentCapabilityPairs) {
    GameBus                  bus;
    HotPathCapabilityTracker tracker;
    constexpr int iterations = 2000;
    constexpr game::CapabilityBits a{0x5555555555ULL, 0xAAAAAAAAAAAAAAAAULL};
    constexpr game::CapabilityBits b{0xAAAAAAAAAAULL, 0x5555555555555555ULL};
    (void)tracker.update(a);
    std::atomic<int>  deliveries{};
    std::atomic<bool> torn{};
    std::barrier<>    start(4);
    auto check = [&] {
        auto const bits = tracker.bits();
        if (bits != a && bits != b) torn.store(true);
    };
    auto stable = bus.subscribeTick([&](auto const&) {
        check();
        ++deliveries;
    });
    auto publish = [&](int offset) {
        start.arrive_and_wait();
        for (int i = 0; i < iterations; ++i) {
            (void)tracker.update((i + offset) % 2 ? a : b);
            bus.publishTick({});
        }
    };
    auto churn = [&] {
        start.arrive_and_wait();
        for (int i = 0; i < iterations; ++i) {
            auto transient = bus.subscribeTick([&](auto const&) { check(); });
            check();
            transient.reset();
        }
    };
    std::thread writerA(publish, 0), writerB(publish, 1), readerA(churn), readerB(churn);
    writerA.join();
    writerB.join();
    readerA.join();
    readerB.join();
    EXPECT_FALSE(torn.load());
    EXPECT_EQ(deliveries.load(), 2 * iterations);
    EXPECT_EQ(bus.subscriberCount(), 1u);
}

} // namespace
} // namespace playback::core::events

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

TEST(ClientCapabilities, ResolvesDependencyPriorityAndDerivedStates) {
    auto makeAvailable = [] {
        game::CapabilitySnapshot s{};
        auto ok = [](char const* name) { return game::CapabilityState{true, "1.0", name, ""}; };
        s.worldSnapshot              = ok("world.serializeColumn");
        s.chunkInjection             = ok("world.markChunkDirty");
        s.readColumnState            = ok("world.readColumnState");
        s.serializeItemRegistry      = ok("world.serializeItemRegistry");
        s.installDimensionDefinition = ok("world.installDimensionDefinition");
        s.registerDimension          = ok("world.registerDimension");
        s.readDimensionDefinitions   = ok("world.readDimensionDefinitions");
        s.columnRetention            = ok("world.retainColumn");
        s.inventoryAndHud            = ok("world.readInventoryAndHud");
        s.packetCodec                = ok("protocol.packetCodec");
        s.packetReplay               = ok("world.applyPacket");
        s.exportClock                = ok("render.exportClock");
        s.frameCapture               = ok("render.requestFrameCapture");
        return s;
    };

    // Self failures remain when every dependency is available.
    auto selfFail = makeAvailable();
    selfFail.worldSnapshot  = {false, "1.0", "world.serializeColumn", "self-snap"};
    selfFail.chunkInjection = {false, "1.0", "world.markChunkDirty", "self-chunk"};
    resolveClientCapabilityDependencies(selfFail);
    EXPECT_FALSE(selfFail.worldSnapshot.available);
    EXPECT_EQ(selfFail.worldSnapshot.reason, "self-snap");
    EXPECT_FALSE(selfFail.chunkInjection.available);
    EXPECT_EQ(selfFail.chunkInjection.reason, "self-chunk");
    EXPECT_TRUE(selfFail.persistentChunks.available);
    EXPECT_TRUE(selfFail.offlineRender.available);
    EXPECT_TRUE(selfFail.asyncExport.available);

    // Multi-failure priority: first missing dependency overrides self and later deps.
    auto multi = makeAvailable();
    multi.worldSnapshot              = {false, "1.0", "world.serializeColumn", "self-snap"};
    multi.chunkInjection             = {false, "1.0", "world.markChunkDirty", "self-chunk"};
    multi.readColumnState            = {false, "1.0", "world.readColumnState", "r-col"};
    multi.serializeItemRegistry      = {false, "1.0", "world.serializeItemRegistry", "r-item"};
    multi.installDimensionDefinition = {false, "1.0", "world.installDimensionDefinition", "r-inst"};
    multi.registerDimension          = {false, "1.0", "world.registerDimension", "r-reg"};
    multi.readDimensionDefinitions   = {false, "1.0", "world.readDimensionDefinitions", "r-read"};
    multi.columnRetention            = {false, "1.0", "world.retainColumn", "r-ret"};
    multi.inventoryAndHud            = {false, "1.0", "world.readInventoryAndHud", "r-inv"};
    multi.packetCodec                = {false, "1.0", "protocol.packetCodec", "r-codec"};
    multi.packetReplay               = {false, "1.0", "world.applyPacket", "r-replay"};
    resolveClientCapabilityDependencies(multi);
    EXPECT_EQ(multi.worldSnapshot.reason, "r-col");
    EXPECT_EQ(multi.chunkInjection.reason, "r-col");
    EXPECT_FALSE(multi.persistentChunks.available);
    EXPECT_EQ(multi.persistentChunks.reason, "r-col");

    // Step through each remaining snapshot dependency priority.
    auto stepSnap = makeAvailable();
    stepSnap.serializeItemRegistry      = {false, "1.0", "world.serializeItemRegistry", "r-item"};
    stepSnap.installDimensionDefinition = {false, "1.0", "world.installDimensionDefinition", "r-inst"};
    stepSnap.registerDimension          = {false, "1.0", "world.registerDimension", "r-reg"};
    stepSnap.readDimensionDefinitions   = {false, "1.0", "world.readDimensionDefinitions", "r-read"};
    stepSnap.inventoryAndHud            = {false, "1.0", "world.readInventoryAndHud", "r-inv"};
    stepSnap.packetCodec                = {false, "1.0", "protocol.packetCodec", "r-codec"};
    stepSnap.columnRetention            = {false, "1.0", "world.retainColumn", "r-ret"};
    stepSnap.packetReplay               = {false, "1.0", "world.applyPacket", "r-replay"};
    resolveClientCapabilityDependencies(stepSnap);
    EXPECT_EQ(stepSnap.worldSnapshot.reason, "r-item");
    EXPECT_EQ(stepSnap.chunkInjection.reason, "r-ret");

    stepSnap.serializeItemRegistry.available = true;
    resolveClientCapabilityDependencies(stepSnap);
    EXPECT_EQ(stepSnap.worldSnapshot.reason, "r-inst");

    stepSnap.installDimensionDefinition.available = true;
    resolveClientCapabilityDependencies(stepSnap);
    EXPECT_EQ(stepSnap.worldSnapshot.reason, "r-reg");

    stepSnap.registerDimension.available = true;
    resolveClientCapabilityDependencies(stepSnap);
    EXPECT_EQ(stepSnap.worldSnapshot.reason, "r-read");

    stepSnap.readDimensionDefinitions.available = true;
    resolveClientCapabilityDependencies(stepSnap);
    EXPECT_EQ(stepSnap.worldSnapshot.reason, "r-inv");

    stepSnap.inventoryAndHud.available = true;
    stepSnap.columnRetention.available = true;
    resolveClientCapabilityDependencies(stepSnap);
    EXPECT_EQ(stepSnap.worldSnapshot.reason, "r-codec");
    EXPECT_EQ(stepSnap.chunkInjection.reason, "r-replay");

    // offlineRender prefers exportClock failure else frameCapture; asyncExport inherits offlineRender.
    auto offline = makeAvailable();
    offline.exportClock  = {false, "1.0", "render.exportClock", "r-clock"};
    offline.frameCapture = {false, "1.0", "render.requestFrameCapture", "r-frame"};
    resolveClientCapabilityDependencies(offline);
    EXPECT_FALSE(offline.offlineRender.available);
    EXPECT_EQ(offline.offlineRender.reason, "r-clock");
    EXPECT_EQ(offline.asyncExport.reason, "r-clock");

    offline.exportClock.available = true;
    resolveClientCapabilityDependencies(offline);
    EXPECT_FALSE(offline.offlineRender.available);
    EXPECT_EQ(offline.offlineRender.reason, "r-frame");
    EXPECT_EQ(offline.asyncExport.reason, "r-frame");
}

TEST(ClientLifecycle, WorldReadyRequiresEveryCommonAndDriverFlag) {
    game::SessionState base{};
    base.inWorld                = true;
    base.playerAvailable        = true;
    base.clientAvailable        = true;
    base.readyToRender          = true;
    base.loadingScreenVisible   = false;
    base.waitingForDimensionAck = false;
    ClientWorldReadyInputs const allIn{true, true, true, true};
    EXPECT_TRUE(isClientWorldReady(base, allIn));

    auto check = [&](auto mutate) {
        auto s  = base;
        auto in = allIn;
        mutate(s, in);
        EXPECT_FALSE(isClientWorldReady(s, in));
    };
    check([](auto& s, auto&) { s.inWorld = false; });
    check([](auto& s, auto&) { s.playerAvailable = false; });
    check([](auto& s, auto&) { s.clientAvailable = false; });
    check([](auto& s, auto&) { s.readyToRender = false; });
    check([](auto& s, auto&) { s.loadingScreenVisible = true; });
    check([](auto& s, auto&) { s.waitingForDimensionAck = true; });
    check([](auto&, auto& in) { in.identity = false; });
    check([](auto&, auto& in) { in.tickReady = false; });
    check([](auto&, auto& in) { in.chunkReady = false; });
    check([](auto&, auto& in) { in.dimensionValid = false; });
}

TEST(ClientLifecycle, PlanClientRefreshHandlesConnectionEpochAndTransition) {
    game::SessionState oldState{};
    oldState.inWorld           = true;
    oldState.connectionId      = 3;
    oldState.guard.sessionId   = 5;
    oldState.guard.dimensionId = 0;
    oldState.levelId           = "world-a";

    // Steady state stays on the same connection and epoch.
    auto steady = planClientRefresh(oldState, oldState, {.hasLevel = true});
    EXPECT_EQ(steady.connection, ClientConnectionAction::Keep);
    EXPECT_FALSE(steady.advanceEpoch);
    EXPECT_FALSE(steady.bindTransition);

    // Leaving world clears the connection ID.
    game::SessionState left{};
    left.inWorld = false;
    auto leave   = planClientRefresh(oldState, left, {.levelChanged = true});
    EXPECT_EQ(leave.connection, ClientConnectionAction::Clear);
    EXPECT_TRUE(leave.advanceEpoch);
    EXPECT_FALSE(leave.bindTransition);

    // Menu-to-menu keeps connection cleared.
    game::SessionState menuOld{};
    game::SessionState menuNext{};
    auto menu = planClientRefresh(menuOld, menuNext, {});
    EXPECT_EQ(menu.connection, ClientConnectionAction::Keep);
    EXPECT_FALSE(menu.advanceEpoch);
    EXPECT_FALSE(menu.bindTransition);

    // First entry into world or server advances connection.
    // Windows ClientDriver.cpp does not gate transition binding on old.inWorld or newDimension:
    // with default transition (session 0, dim 0) and newConnection == false, it binds to the new epoch.
    game::SessionState entered{};
    entered.inWorld = true;
    entered.levelId = "world-a";
    auto enterWorld = planClientRefresh(menuOld, entered, {.levelChanged = true, .hasLevel = true});
    EXPECT_EQ(enterWorld.connection, ClientConnectionAction::Advance);
    EXPECT_TRUE(enterWorld.advanceEpoch);
    EXPECT_TRUE(enterWorld.bindTransition);

    game::SessionState serverOnly{};
    serverOnly.inServer = true;
    auto enterServer    = planClientRefresh(menuOld, serverOnly, {});
    EXPECT_EQ(enterServer.connection, ClientConnectionAction::Advance);

    // Dimension change binds matching transition when not starting a new connection.
    auto nether              = oldState;
    nether.guard.dimensionId = 1;
    auto dimPlan             = planClientRefresh(
        oldState,
        nether,
        {.hasLevel = true, .transitionSession = 5, .targetDimension = 1}
    );
    EXPECT_EQ(dimPlan.connection, ClientConnectionAction::Keep);
    EXPECT_TRUE(dimPlan.advanceEpoch);
    EXPECT_TRUE(dimPlan.bindTransition);

    // Explicit newConnection advances epoch/connection and blocks transition binding.
    auto newConnPlan = planClientRefresh(
        oldState,
        nether,
        {.newConnection = true, .hasLevel = true, .transitionSession = 5, .targetDimension = 1}
    );
    EXPECT_EQ(newConnPlan.connection, ClientConnectionAction::Advance);
    EXPECT_TRUE(newConnPlan.advanceEpoch);
    EXPECT_FALSE(newConnPlan.bindTransition);

    // Level change triggers epoch advance; mismatched transition or missing level skips binding.
    auto otherLevel    = oldState;
    otherLevel.levelId = "world-b";
    auto levelPlan     = planClientRefresh(
        oldState,
        otherLevel,
        {.hasLevel = true, .transitionSession = 4, .targetDimension = 0}
    );
    EXPECT_EQ(levelPlan.connection, ClientConnectionAction::Keep);
    EXPECT_TRUE(levelPlan.advanceEpoch);
    EXPECT_FALSE(levelPlan.bindTransition);

    auto noLevelPlan = planClientRefresh(
        oldState,
        nether,
        {.hasLevel = false, .transitionSession = 5, .targetDimension = 1}
    );
    EXPECT_TRUE(noLevelPlan.advanceEpoch);
    EXPECT_FALSE(noLevelPlan.bindTransition);

    auto newDimFlag = planClientRefresh(oldState, oldState, {.newDimension = true, .hasLevel = true});
    EXPECT_TRUE(newDimFlag.advanceEpoch);
}

TEST(ClientLifecycle, ShouldAnnounceCapabilitiesChecksFirstAndKeyFlags) {
    game::CapabilitySnapshot oldCaps{};
    game::CapabilitySnapshot nextCaps{};
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));

    oldCaps.revision = 1;
    EXPECT_FALSE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, true, false));
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, true));

    nextCaps.packetCapture.available = true;
    EXPECT_FALSE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));
    nextCaps.packetCapture.available = false;

    nextCaps.fmodCapture.available = true;
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));
    nextCaps.fmodCapture.available = false;

    nextCaps.frameCapture.available = true;
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));
    nextCaps.frameCapture.available = false;

    nextCaps.worldLaunch.available = true;
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));
    nextCaps.worldLaunch.available = false;

    nextCaps.exportClock.available = true;
    EXPECT_TRUE(shouldAnnounceClientCapabilities(oldCaps, nextCaps, false, false));
}

TEST(ClientGameBus, MakeClientFormClosePacketEmitsOnlyWhenLeavingFormWhileRecording) {
    static_assert(std::is_same_v<decltype(kClientLocalViewSampleRate), std::int32_t const>);
    EXPECT_EQ(kClientLocalViewSampleRate, 60);

    auto const close = makeClientFormClosePacket(
        game::PacketCaptureMode::Recording, "third_party_server_screen", "hud_screen", true, true
    );
    ASSERT_TRUE(close.has_value());
    EXPECT_EQ(close->packetId, protocol::PacketIds::ClientboundCloseScreen);
    EXPECT_EQ(close->direction, game::PacketDirection::Inbound);
    EXPECT_TRUE(close->payload.empty());
    EXPECT_EQ(close->connectionId, 0u);
    EXPECT_FALSE(close->synthetic);

    for (auto mode : {
             game::PacketCaptureMode::Off,
             game::PacketCaptureMode::Passive,
             game::PacketCaptureMode::Paused,
             game::PacketCaptureMode::ReplayRequests,
         }) {
        EXPECT_FALSE(makeClientFormClosePacket(mode, "third_party_server_screen", "hud_screen", true, true).has_value());
    }
    EXPECT_FALSE(makeClientFormClosePacket(
        game::PacketCaptureMode::Recording, "third_party_server_screen", "hud_screen", false, true
    ).has_value());
    EXPECT_FALSE(makeClientFormClosePacket(
        game::PacketCaptureMode::Recording, "third_party_server_screen", "hud_screen", true, false
    ).has_value());
    EXPECT_FALSE(makeClientFormClosePacket(
        game::PacketCaptureMode::Recording, "third_party_server_screen", "third_party_server_screen", true, true
    ).has_value());
    EXPECT_FALSE(makeClientFormClosePacket(
        game::PacketCaptureMode::Recording, "hud_screen", "pause_screen", true, true
    ).has_value());
}

TEST(ClientGameBus, AcceptsClientCapturePacketMatchesModeAndConnectionRules) {
    game::PacketView outboundSubChunk{};
    outboundSubChunk.direction    = game::PacketDirection::Outbound;
    outboundSubChunk.packetId     = protocol::PacketIds::SubChunkRequestPacket;
    outboundSubChunk.connectionId = 7;

    game::PacketView inboundSubChunk = outboundSubChunk;
    inboundSubChunk.direction        = game::PacketDirection::Inbound;

    game::PacketView outboundOther = outboundSubChunk;
    outboundOther.packetId         = protocol::PacketIds::MovePlayer;

    game::PacketView zeroConn = outboundOther;
    zeroConn.connectionId     = 0;

    EXPECT_FALSE(acceptsClientCapturePacket(game::PacketCaptureMode::Off, outboundSubChunk, 7u));
    EXPECT_TRUE(acceptsClientCapturePacket(game::PacketCaptureMode::ReplayRequests, outboundSubChunk, 7u));
    EXPECT_FALSE(acceptsClientCapturePacket(game::PacketCaptureMode::ReplayRequests, inboundSubChunk, 7u));
    EXPECT_FALSE(acceptsClientCapturePacket(game::PacketCaptureMode::ReplayRequests, outboundOther, 7u));

    for (auto mode : {
             game::PacketCaptureMode::Passive,
             game::PacketCaptureMode::Recording,
             game::PacketCaptureMode::Paused,
         }) {
        EXPECT_TRUE(acceptsClientCapturePacket(mode, outboundOther, 7u));
        EXPECT_TRUE(acceptsClientCapturePacket(mode, inboundSubChunk, 7u));
        EXPECT_TRUE(acceptsClientCapturePacket(mode, zeroConn, 7u));
        EXPECT_FALSE(acceptsClientCapturePacket(mode, outboundOther, 8u));
        EXPECT_FALSE(acceptsClientCapturePacket(mode, outboundOther, 0u));
        EXPECT_TRUE(acceptsClientCapturePacket(mode, outboundOther, std::nullopt));
    }
}

} // namespace
} // namespace playback::core::events

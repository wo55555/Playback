#include "playback/app/Playback.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace {

namespace game = playback::game;
namespace fake = game::fake;
using game::ErrorCode;
using game::TaskOutcome;
using playback::app::LifecycleCallbacks;
using playback::app::LifecycleState;
using playback::app::Playback;
using Steps = std::vector<int>;
using Trace = std::vector<std::string>;

const Steps allSteps{1, 2, 3, 4, 5, 6, 7};
const Trace quiescing{"detachIngress", "releaseInputForFocusLoss", "quiesceCallbacks"};
const Trace shutdownTrace{
    "detachIngress",
    "releaseInputForFocusLoss",
    "quiesceCallbacks",
    "stopCapture",
    "clearExportClockOverride",
    "drainTasks",
    "drainCaptures",
    "drainReceipts",
    "flushGainRelease",
    "releaseAudioResources",
    "releaseRenderResources",
    "releaseResources"
};

template <class T>
ErrorCode codeOf(const game::Result<T>& result) {
    const auto* error = game::errorOf(result);
    return error ? error->code : ErrorCode::None;
}

struct Host {
    fake::ScopedFakeContext context;
    game::Context&          ctx = *context;
    Playback                app{ctx};

    Host() { fake::setAllCapabilitiesAvailable(ctx, true); }

    void expectSettled() const {
        EXPECT_EQ(app.state(), LifecycleState::Stopped);
        EXPECT_EQ(game::system::pendingTaskCount(ctx), 0u);
        EXPECT_EQ(game::render::pendingCaptureCount(ctx), 0u);
        EXPECT_EQ(game::audio::pendingReceiptCount(ctx), 0u);
        EXPECT_TRUE(app.isSettled());
    }
};

TEST(PlaybackLifecycleTest, RepeatedStartStopAndIdempotentStop) {
    int                ticks   = 0;
    int                packets = 0;
    LifecycleCallbacks callbacks;
    callbacks.ingress.onClientTick = [&](const auto&) { ++ticks; };
    callbacks.ingress.onPacket     = [&](const auto&) { ++packets; };
    Host host;
    for (int cycle = 1; cycle <= 2; ++cycle) {
        ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
        EXPECT_TRUE(host.app.isRunning());
        EXPECT_EQ(host.app.generation(), static_cast<std::uint64_t>(cycle));
        EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Busy);
        EXPECT_EQ(host.app.generation(), static_cast<std::uint64_t>(cycle));
        fake::emitClientTick(host.ctx, {});
        fake::emitPacket(host.ctx, {});
        EXPECT_EQ(ticks, cycle);
        EXPECT_EQ(packets, cycle);

        ASSERT_TRUE(game::isOk(host.app.stop()));
        host.expectSettled();
        fake::clearTrace(host.ctx);
        EXPECT_TRUE(game::isOk(host.app.stop()));
        EXPECT_TRUE(fake::traceSnapshot(host.ctx).empty());
        fake::emitClientTick(host.ctx, {});
        fake::emitPacket(host.ctx, {});
        EXPECT_EQ(ticks, cycle);
        EXPECT_EQ(packets, cycle);
    }
}

TEST(PlaybackLifecycleTest, RecordingIngressClosesBeforeProducerShutdownAndStaysClosed) {
    Trace events;
    Host  host;
    auto  emit = [&] {
        fake::emitClientUpdate(host.ctx, {91});
        fake::emitDimensionTransitionPending(host.ctx, 2);
        fake::emitLocalViewFrame(host.ctx, 0.75f);
        fake::emitMemorySound(host.ctx, {"chime", "abc", 3});
    };
    LifecycleCallbacks callbacks;
    callbacks.ingress.onClientUpdate = [&](const game::ClientUpdateSample& sample) {
        EXPECT_EQ(sample.steadyTimeNs, 91);
        EXPECT_EQ(sample.guard, host.app.sessionState().guard);
        events.emplace_back("update");
    };
    callbacks.ingress.onDimensionTransitionPending = [&](std::int32_t id) {
        EXPECT_EQ(id, 2);
        events.emplace_back("dimension");
    };
    callbacks.ingress.onLocalViewFrame = [&](float alpha) {
        EXPECT_FLOAT_EQ(alpha, 0.75f);
        events.emplace_back("frame");
    };
    callbacks.ingress.onMemorySound = [&](const game::MemorySoundEvent& sound) {
        EXPECT_EQ(sound.soundName, "chime");
        EXPECT_EQ(std::string_view(sound.data, sound.size), "abc");
        events.emplace_back("sound");
    };
    callbacks.onStopRecording = [&, emit] {
        events.emplace_back("stop");
        emit();
    };
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    emit();
    EXPECT_EQ(events, (Trace{"update", "dimension", "frame", "sound"}));
    ASSERT_TRUE(game::isOk(host.app.stop()));
    host.expectSettled();
    emit();
    EXPECT_EQ(events, (Trace{"update", "dimension", "frame", "sound", "stop"}));
}

TEST(PlaybackLifecycleTest, RestartReplacesUpdateHandlerAndRejectsFirstGenerationGuard) {
    Trace              events;
    Host               host;
    LifecycleCallbacks callbacks;
    callbacks.ingress.onClientUpdate = [&](const auto&) { events.emplace_back("first"); };
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    const auto first = host.app.sessionState().guard;
    fake::emitClientUpdate(host.ctx, {1, first});
    ASSERT_TRUE(game::isOk(host.app.stop()));
    host.expectSettled();
    callbacks.ingress.onClientUpdate = [&](const auto&) { events.emplace_back("second"); };
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    const auto second = host.app.sessionState().guard;
    EXPECT_GT(second.generation, first.generation);
    EXPECT_EQ(host.app.generation(), 2u);
    EXPECT_EQ(codeOf(host.app.leaveWorld(first)), ErrorCode::StaleSession);
    EXPECT_EQ(host.app.sessionState().guard, second);
    fake::emitClientUpdate(host.ctx, {2, first});
    EXPECT_EQ(events, Trace{"first"});
    fake::emitClientUpdate(host.ctx, {3, second});
    EXPECT_EQ(events, (Trace{"first", "second"}));
    ASSERT_TRUE(game::isOk(host.app.stop()));
    host.expectSettled();
}

TEST(PlaybackLifecycleTest, SevenShutdownStepsExactContractOrder) {
    Steps                    steps;
    Trace                    events;
    std::vector<TaskOutcome> tasks;
    std::vector<ErrorCode>   frames;
    std::vector<TaskOutcome> audio;
    Host                     host;
    LifecycleCallbacks       callbacks;
    callbacks.onShutdownStep = [&](std::uint8_t step, std::string_view) {
        steps.push_back(step);
        if (step == 7) {
            EXPECT_TRUE(host.app.isSettled());
            EXPECT_EQ(fake::traceSnapshot(host.ctx), Trace(shutdownTrace.begin(), shutdownTrace.end() - 3));
        }
    };
    auto producer = [&](const char* name) {
        EXPECT_EQ(steps, (Steps{1, 2, 3, 4}));
        EXPECT_EQ(fake::traceSnapshot(host.ctx), quiescing);
        events.emplace_back(name);
    };
    callbacks.onStopRecording = [producer] { producer("recording"); };
    callbacks.onStopReplay    = [producer] { producer("replay"); };
    callbacks.onStopExport    = [producer] { producer("export"); };
    callbacks.onJoinWorkers   = [&] {
        EXPECT_EQ(steps, (Steps{1, 2, 3, 4, 5, 6}));
        EXPECT_EQ(fake::traceSnapshot(host.ctx), Trace(shutdownTrace.begin(), shutdownTrace.end() - 3));
        events.emplace_back("join");
    };
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    const auto task = host.app.postWork(
        host.app.sessionState().guard,
        [] {},
        [&](TaskOutcome outcome) {
            events.emplace_back("task");
            tasks.push_back(outcome);
        }
    );
    const auto frame     = host.app.requestFrameCapture({1, 1}, [&](game::FrameCaptureReceipt receipt) {
        events.emplace_back("frame");
        frames.push_back(receipt.error.code);
    });
    const auto recording = host.app.startAudioCapture(
        [](game::AudioChunk) {},
        [&](game::AudioReceipt receipt) {
            events.emplace_back("audio");
            audio.push_back(receipt.outcome);
        }
    );
    ASSERT_TRUE(game::isOk(task));
    ASSERT_TRUE(game::isOk(frame));
    ASSERT_TRUE(game::isOk(recording));
    EXPECT_EQ(game::system::pendingTaskCount(host.ctx), 1u);
    EXPECT_EQ(game::render::pendingCaptureCount(host.ctx), 1u);
    EXPECT_EQ(game::audio::pendingReceiptCount(host.ctx), 1u);
    fake::clearTrace(host.ctx);
    ASSERT_TRUE(game::isOk(host.app.stop()));
    EXPECT_TRUE(game::isOk(host.app.stop()));
    EXPECT_EQ(steps, allSteps);
    EXPECT_EQ(events, (Trace{"recording", "replay", "export", "task", "frame", "audio", "join"}));
    EXPECT_EQ(tasks, std::vector<TaskOutcome>{TaskOutcome::Shutdown});
    EXPECT_EQ(frames, std::vector<ErrorCode>{ErrorCode::Cancelled});
    EXPECT_EQ(audio, std::vector<TaskOutcome>{TaskOutcome::Shutdown});
    EXPECT_EQ(fake::traceSnapshot(host.ctx), shutdownTrace);
    host.expectSettled();
}

void checkCallbackStop(bool fromPacket) {
    Steps              steps;
    int                calls = 0;
    Host               host;
    LifecycleCallbacks callbacks;
    callbacks.onShutdownStep = [&](std::uint8_t step, std::string_view) { steps.push_back(step); };
    auto stopInside          = [&] {
        if (++calls != 1) return;
        if (fromPacket) {
            EXPECT_TRUE(host.app.requestStop());
            EXPECT_EQ(host.app.state(), LifecycleState::Stopping);
            EXPECT_EQ(steps, (Steps{1, 2}));
            EXPECT_EQ(fake::traceSnapshot(host.ctx), (Trace{"detachIngress", "releaseInputForFocusLoss"}));
            EXPECT_EQ(codeOf(host.app.refreshCapabilities(game::RefreshReason::Manual)), ErrorCode::Rejected);
        }
        EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Busy);
        EXPECT_EQ(host.app.state(), LifecycleState::StoppingDeferred);
        EXPECT_EQ(steps, (Steps{1, 2, 3}));
        EXPECT_EQ(fake::traceSnapshot(host.ctx), quiescing);
        auto result = host.app.postWork(host.app.sessionState().guard, [] {}, [](TaskOutcome) {});
        EXPECT_EQ(codeOf(result), ErrorCode::Rejected);
    };
    callbacks.ingress.onClientTick = [&](const auto&) { stopInside(); };
    callbacks.ingress.onPacket     = [&](const auto&) { stopInside(); };
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    fake::clearTrace(host.ctx);
    if (fromPacket) fake::emitPacket(host.ctx, {});
    else fake::emitClientTick(host.ctx, {});
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(host.app.state(), LifecycleState::StoppingDeferred);
    fake::emitClientTick(host.ctx, {});
    fake::emitPacket(host.ctx, {});
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Rejected);
    ASSERT_TRUE(game::isOk(host.app.stop()));
    EXPECT_EQ(steps, allSteps);
    auto expected = shutdownTrace;
    expected.insert(expected.begin() + 3, "quiesceCallbacks");
    EXPECT_EQ(fake::traceSnapshot(host.ctx), expected);
    host.expectSettled();
    ASSERT_TRUE(game::isOk(host.app.start()));
    EXPECT_EQ(host.app.generation(), 2u);
    EXPECT_TRUE(game::isOk(host.app.stop()));
}

TEST(PlaybackLifecycleTest, CallbackInitiatedStopNeverDeadlocks) { checkCallbackStop(false); }

TEST(PlaybackLifecycleTest, PacketCallbackInitiatedStopNeverDeadlocks) { checkCallbackStop(true); }

TEST(PlaybackLifecycleTest, CrossThreadStopQuiescesInFlightCallback) {
    std::promise<void> entered;
    std::promise<void> release;
    auto               gate = release.get_future();
    std::atomic<int>   lastStep{0};
    Steps              steps;
    LifecycleCallbacks callbacks;
    callbacks.ingress.onClientTick = [&](const auto&) {
        entered.set_value();
        gate.wait();
    };
    callbacks.onShutdownStep = [&](std::uint8_t step, std::string_view) {
        steps.push_back(step);
        lastStep.store(step);
    };
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    fake::clearTrace(host.ctx);
    auto       tick  = std::async(std::launch::async, [&] { fake::emitClientTick(host.ctx, {}); });
    const auto ready = entered.get_future().wait_for(std::chrono::seconds(5));
    if (ready != std::future_status::ready) release.set_value();
    ASSERT_EQ(ready, std::future_status::ready);
    auto stop = std::async(std::launch::async, [&] { return host.app.stop(); });

    // The step notification precedes the call. Wait for the fake to enter quiescence itself.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    Trace      trace;
    do {
        trace = fake::traceSnapshot(host.ctx);
        if (trace.size() >= quiescing.size()) break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    const auto waiting  = stop.wait_for(std::chrono::milliseconds(10));
    const auto progress = lastStep.load();
    const auto inFlight = fake::inFlightCallbackCount(host.ctx);
    release.set_value();
    tick.get();
    const auto status = stop.get();
    EXPECT_EQ(trace, quiescing);
    EXPECT_EQ(waiting, std::future_status::timeout);
    EXPECT_EQ(progress, 3);
    EXPECT_EQ(inFlight, 1u);
    EXPECT_TRUE(game::isOk(status));
    EXPECT_EQ(steps, allSteps);
    EXPECT_EQ(fake::traceSnapshot(host.ctx), shutdownTrace);
    host.expectSettled();
}

TEST(PlaybackLifecycleTest, QueueEvictionAndShutdownDrainSettleExactlyOnce) {
    std::array<std::vector<TaskOutcome>, 4> tasks;
    std::array<std::vector<ErrorCode>, 4>   frames;
    int                                     runs = 0;
    Host                                    host;
    fake::setMaxPendingTasks(host.ctx, 2);
    fake::setMaxPendingCaptures(host.ctx, 2);
    ASSERT_TRUE(game::isOk(host.app.start()));
    const auto guard = host.app.sessionState().guard;
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        auto task =
            host.app.postWork(guard, [&] { ++runs; }, [&, i](TaskOutcome result) { tasks[i].push_back(result); });
        auto frame = host.app.requestFrameCapture({1, 1}, [&, i](game::FrameCaptureReceipt receipt) {
            frames[i].push_back(receipt.error.code);
        });
        ASSERT_TRUE(game::isOk(task));
        ASSERT_TRUE(game::isOk(frame));
        EXPECT_EQ(game::system::pendingTaskCount(host.ctx), i == 0 ? 1u : 2u);
        EXPECT_EQ(game::render::pendingCaptureCount(host.ctx), i == 0 ? 1u : 2u);
    }
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(tasks[i], std::vector<TaskOutcome>{TaskOutcome::Evicted});
        EXPECT_EQ(frames[i], std::vector<ErrorCode>{ErrorCode::Evicted});
        EXPECT_TRUE(tasks[i + 2].empty());
        EXPECT_TRUE(frames[i + 2].empty());
    }
    ASSERT_TRUE(game::isOk(host.app.stop()));
    EXPECT_TRUE(game::isOk(host.app.stop()));
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        EXPECT_EQ(tasks[i], std::vector<TaskOutcome>{i < 2 ? TaskOutcome::Evicted : TaskOutcome::Shutdown});
        EXPECT_EQ(frames[i], std::vector<ErrorCode>{i < 2 ? ErrorCode::Evicted : ErrorCode::Cancelled});
    }
    EXPECT_EQ(runs, 0);
    host.expectSettled();
}

TEST(PlaybackLifecycleTest, UnsettledStepSixRetriesWithoutRepeatingHooks) {
    Steps                    steps;
    Trace                    hooks;
    std::vector<TaskOutcome> results;
    Host                     host;
    LifecycleCallbacks       callbacks;
    callbacks.onShutdownStep  = [&](std::uint8_t step, std::string_view) { steps.push_back(step); };
    callbacks.onStopRecording = [&] { hooks.emplace_back("recording"); };
    callbacks.onStopReplay    = [&] { hooks.emplace_back("replay"); };
    callbacks.onStopExport    = [&] { hooks.emplace_back("export"); };
    callbacks.onJoinWorkers   = [&] {
        hooks.emplace_back("join");
        // Simulate a worker handing off its last task after the first drain.
        auto result = game::system::postToGameThread(
            host.ctx,
            host.app.sessionState().guard,
            [] {},
            [&](TaskOutcome outcome) { results.push_back(outcome); }
        );
        EXPECT_TRUE(game::isOk(result));
    };
    ASSERT_TRUE(game::isOk(host.app.start(callbacks)));
    fake::clearTrace(host.ctx);
    EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Busy);
    EXPECT_EQ(host.app.state(), LifecycleState::Stopping);
    EXPECT_FALSE(host.app.isSettled());
    EXPECT_EQ(game::system::pendingTaskCount(host.ctx), 1u);
    EXPECT_TRUE(results.empty());
    EXPECT_EQ(steps, (Steps{1, 2, 3, 4, 5, 6}));
    EXPECT_EQ(fake::traceSnapshot(host.ctx), Trace(shutdownTrace.begin(), shutdownTrace.end() - 3));
    fake::clearTrace(host.ctx);
    ASSERT_TRUE(game::isOk(host.app.stop()));
    EXPECT_EQ(fake::traceSnapshot(host.ctx), Trace(shutdownTrace.begin() + 5, shutdownTrace.end()));
    EXPECT_EQ(results, std::vector<TaskOutcome>{TaskOutcome::Shutdown});
    EXPECT_EQ(steps, allSteps);
    EXPECT_EQ(hooks, (Trace{"recording", "replay", "export", "join"}));
    host.expectSettled();
}

TEST(PlaybackLifecycleTest, AdmissionGatingRejectsWhenNotRunning) {
    int  calls = 0;
    Host host;
    auto check = [&] {
        fake::clearTrace(host.ctx);
        const auto                guard    = host.app.sessionState().guard;
        const auto                revision = host.app.capabilities().revision;
        game::InputAuthorityState input;
        input.consumeAllInput = true;
        auto count            = [&](auto...) { ++calls; };
        EXPECT_EQ(codeOf(host.app.postWork(guard, count, count)), ErrorCode::Rejected);
        EXPECT_EQ(codeOf(host.app.leaveWorld(guard)), ErrorCode::Rejected);
        EXPECT_EQ(codeOf(host.app.setInputAuthority(input)), ErrorCode::Rejected);
        EXPECT_EQ(codeOf(host.app.requestFrameCapture({1, 1}, count)), ErrorCode::Rejected);
        EXPECT_EQ(codeOf(host.app.startAudioCapture(count, count)), ErrorCode::Rejected);
        EXPECT_EQ(codeOf(host.app.refreshCapabilities(game::RefreshReason::Manual)), ErrorCode::Rejected);
        EXPECT_TRUE(fake::traceSnapshot(host.ctx).empty());
        EXPECT_FALSE(fake::lastInputAuthority(host.ctx).consumeAllInput);
        EXPECT_EQ(host.app.sessionState().guard, guard);
        EXPECT_EQ(host.app.capabilities().revision, revision);
        EXPECT_EQ(calls, 0);
        host.expectSettled();
    };
    check();
    ASSERT_TRUE(game::isOk(host.app.start()));
    ASSERT_TRUE(game::isOk(host.app.stop()));
    check();
}

TEST(PlaybackLifecycleTest, AbruptExitDoesNotRunBlockingShutdown) {
    int                     ticks = 0;
    fake::ScopedFakeContext context;
    fake::setAllCapabilitiesAvailable(*context, true);
    {
        Playback           app(*context);
        LifecycleCallbacks callbacks;
        callbacks.ingress.onClientTick = [&](const auto&) { ++ticks; };
        ASSERT_TRUE(game::isOk(app.start(callbacks)));
        fake::clearTrace(*context);
        app.releaseForAbruptExit();
        EXPECT_TRUE(app.isStopping());
        fake::emitClientTick(*context, {});
    }
    fake::emitClientTick(*context, {});
    EXPECT_EQ(ticks, 0);
    EXPECT_TRUE(fake::traceSnapshot(*context).empty());
}

TEST(PlaybackLifecycleTest, StartFailureRollsBackCleanly) {
    Host host;
    fake::setAllCapabilitiesAvailable(host.ctx, false, "probe failed");
    fake::setProbeResult(host.ctx, game::makeError(ErrorCode::Failed, "test", "probeStartup", "probe failed"));
    const auto revision = host.app.capabilities().revision;
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Failed);
    host.expectSettled();
    EXPECT_EQ(host.app.generation(), 0u);
    EXPECT_EQ(fake::traceSnapshot(host.ctx), Trace{"probeStartup"});
    const auto snapshot = host.app.capabilities();
    EXPECT_GT(snapshot.revision, revision);
    EXPECT_FALSE(snapshot.clientTick.available);
    EXPECT_EQ(snapshot.clientTick.reason, "probe failed");
    fake::setProbeResult(host.ctx, game::okStatus());
    fake::setAllCapabilitiesAvailable(host.ctx, true);
    ASSERT_TRUE(game::isOk(host.app.start()));
    EXPECT_TRUE(host.app.isRunning());
    EXPECT_TRUE(host.app.capabilities().clientTick.available);
    EXPECT_EQ(host.app.generation(), 1u);
    ASSERT_TRUE(game::isOk(host.app.stop()));
    host.expectSettled();
}

} // namespace

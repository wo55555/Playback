#include "playback/Playback.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <string>
#include <utility>
#include <vector>

#include "fakes/FakeGame.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/replay/Replayer.h"
#include "playback/utils/PathUtf8.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace {
namespace game = playback::game;
namespace fake = game::fake;
using game::ErrorCode;
using game::PacketCaptureMode;
using game::TaskOutcome;
using playback::FeatureHost;
using playback::FeatureStatus;
using playback::LifecycleState;
using playback::Playback;
using Trace = std::vector<std::string>;

template <class T>
ErrorCode codeOf(game::Result<T> const& result) {
    auto const* error = game::errorOf(result);
    return error ? error->code : ErrorCode::None;
}

struct Host {
    playback::testing::ScopedTempDir files;
    fake::ScopedFakeContext          context;
    game::Context&                   ctx = *context;
    Playback                         app{ctx};

    Host() {
        using playback::core::util::pathToUtf8;
        fake::setStoragePaths(ctx, {pathToUtf8(files.path()), pathToUtf8(files.child("replays")),
                                    pathToUtf8(files.child("cache")), pathToUtf8(files.child("config")),
                                    pathToUtf8(files.child("worlds")), pathToUtf8(files.child("exports"))});
        fake::setAllCapabilitiesAvailable(ctx, true);
    }

    game::WorldGuard guard() const { return game::client::sessionState(ctx).guard; }
    PacketCaptureMode mode() const { return fake::recordingState(ctx).mode; }

    void expectSettled() {
        EXPECT_EQ(app.state(), LifecycleState::Stopped);
        EXPECT_TRUE(app.isSettled());
        EXPECT_FALSE(app.editorBinding().has_value());
        EXPECT_FALSE(app.renderReleaseRequested());
        EXPECT_EQ(mode(), PacketCaptureMode::Off);
        EXPECT_EQ(fake::inFlightCallbackCount(ctx), 0u);
        EXPECT_FALSE(fake::runNextTask(ctx));
        EXPECT_FALSE(fake::completeNextFrameCapture(ctx));
        EXPECT_FALSE(fake::completeNextAudioReceipt(ctx));
        EXPECT_FALSE(fake::activeMasterGain(ctx).has_value());
        EXPECT_FALSE(fake::lastInputAuthority(ctx).consumeAllInput);
    }

    void finishStop() {
        if (!app.renderReleaseRequested()) EXPECT_EQ(codeOf(app.stop()), ErrorCode::Busy);
        ASSERT_TRUE(app.renderReleaseRequested());
        EXPECT_EQ(app.state(), LifecycleState::StoppingDeferred);
        EXPECT_FALSE(app.editorBinding().has_value());
        EXPECT_FALSE(app.isSettled());
        app.renderReleased(game::render::releaseRenderResources(ctx));
        EXPECT_FALSE(app.renderReleaseRequested());
        ASSERT_TRUE(game::isOk(app.stop()));
        expectSettled();
    }
};

TEST(FeatureHostTest, FormatsSingleLineReportsForEveryCapability) {
    game::CapabilitySnapshot caps;
    caps.packetCapture.available = true;
    caps.packetCapture.reason = " \tready\r\n  for capture \t";
    caps.nativeSpatialAudio.reason = " \n";
    auto const reports = FeatureHost::evaluate(caps);
    ASSERT_EQ(reports.size(), 40u);
    EXPECT_EQ(FeatureHost::formatLine(reports.front()),
              "feature=client_tick status=failed reason=required_capability_unavailable detail=unspecified");
    EXPECT_EQ(FeatureHost::formatLine(reports[1]), "feature=packet_capture status=enabled reason=ok detail=ready for capture");
    EXPECT_EQ(reports[1].detail, "ready for capture");
    EXPECT_EQ(FeatureHost::formatLine({"audio_capture", FeatureStatus::Skipped, " not\t ready ", "a\r\nb"}),
              "feature=audio_capture status=skipped reason=not_ready detail=a b");
    for (auto const& report : reports) {
        EXPECT_EQ(std::ranges::count(reports, report.id, &playback::FeatureReport::id), 1);
        if (report.id == "native_spatial_audio") {
            EXPECT_EQ(FeatureHost::formatLine(report),
                      "feature=native_spatial_audio status=skipped reason=optional_capability_unavailable detail=unspecified");
        } else if (report.id != "packet_capture") {
            EXPECT_EQ(report.status, FeatureStatus::Failed);
        }
    }
    EXPECT_EQ(std::ranges::count(reports, FeatureStatus::Skipped, &playback::FeatureReport::status), 1);
}

TEST(FeatureHostTest, LogsOnlyChangedReportsUntilReset) {
    Host host;
    FeatureHost features;
    auto caps = game::client::capabilities(host.ctx);
    auto const first = features.reconcile(host.ctx, caps);
    ASSERT_EQ(first.size(), 40u);
    EXPECT_EQ(first, features.reports());
    Trace expected;
    for (auto const& report : first) {
        EXPECT_EQ(report.status, FeatureStatus::Enabled);
        EXPECT_EQ(report.detail, "none");
        expected.push_back(FeatureHost::formatLine(report));
    }
    EXPECT_EQ(fake::logMessages(host.ctx), expected);
    EXPECT_TRUE(features.reconcile(host.ctx, caps).empty());
    ++caps.revision;
    EXPECT_TRUE(features.reconcile(host.ctx, caps).empty());
    EXPECT_EQ(fake::logMessages(host.ctx), expected);
    caps.packetCapture.available = false;
    caps.packetCapture.reason = "missing\nsource";
    auto changed = features.reconcile(host.ctx, caps);
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed.front().id, "packet_capture");
    EXPECT_EQ(changed.front().status, FeatureStatus::Failed);
    EXPECT_FALSE(features.isEnabled("packet_capture"));
    EXPECT_FALSE(features.find("unknown").has_value());
    expected.push_back("feature=packet_capture status=failed reason=required_capability_unavailable detail=missing source");
    caps.packetCapture.reason = "missing source";
    EXPECT_TRUE(features.reconcile(host.ctx, caps).empty());
    caps.packetCapture.reason = "unavailable";
    changed = features.reconcile(host.ctx, caps);
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(features.find("packet_capture"), std::optional{changed.front()});
    expected.push_back("feature=packet_capture status=failed reason=required_capability_unavailable detail=unavailable");
    EXPECT_EQ(fake::logMessages(host.ctx), expected);
    features.reset();
    EXPECT_TRUE(features.reports().empty());
    EXPECT_EQ(features.reconcile(host.ctx, caps), FeatureHost::evaluate(caps));
    EXPECT_EQ(fake::logMessages(host.ctx).size(), expected.size() + first.size());
}

TEST(PlaybackLifecycleTest, RepeatedStartStopAndIdempotentStop) {
    Host host;
    host.expectSettled();
    EXPECT_FALSE(host.app.requestStop());
    for (std::uint64_t cycle = 1; cycle <= 2; ++cycle) {
        ASSERT_TRUE(game::isOk(host.app.start()));
        EXPECT_EQ(host.app.featureHost().reports(), FeatureHost::evaluate(game::client::capabilities(host.ctx)));
        EXPECT_TRUE(host.app.featureHost().isEnabled("packet_capture"));
        EXPECT_EQ(std::ranges::count(fake::logMessages(host.ctx), "feature=packet_capture status=enabled reason=ok detail=none"),
                  static_cast<std::ptrdiff_t>(cycle));
        EXPECT_TRUE(host.app.isRunning());
        EXPECT_EQ(host.app.generation(), cycle);
        EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Busy);
        EXPECT_EQ(host.app.generation(), cycle);
        EXPECT_EQ(host.mode(), PacketCaptureMode::Passive);
        {
            auto binding = host.app.editorBinding();
            ASSERT_TRUE(binding.has_value());
            EXPECT_EQ(&binding->replayer.context(), &host.ctx);
            EXPECT_FALSE(binding->replayer.isActive());
            EXPECT_FALSE(binding->recorder.isRecording());
        }
        fake::clearTrace(host.ctx);
        fake::emitClientTick(host.ctx, {});
        fake::emitPacket(host.ctx, {});
        auto const trace = fake::traceSnapshot(host.ctx);
        EXPECT_EQ(std::ranges::count(trace, "tick"), 1);
        EXPECT_EQ(std::ranges::count(trace, "packet"), 1);
        host.finishStop();
        EXPECT_TRUE(host.app.featureHost().reports().empty());
        fake::clearTrace(host.ctx);
        EXPECT_TRUE(game::isOk(host.app.stop()));
        fake::emitClientTick(host.ctx, {});
        fake::emitPacket(host.ctx, {});
        EXPECT_TRUE(fake::traceSnapshot(host.ctx).empty());
    }
}

TEST(PlaybackLifecycleTest, BindingRoutesRecordingAndLiveReplayTransitions) {
    // AsyncArchiveWriter resolves its staging directory through the process-wide context.
    struct RestoreStorage {
        game::StoragePaths paths = std::get<game::StoragePaths>(game::system::storagePaths(game::activeContext()));
        ~RestoreStorage() { fake::setStoragePaths(game::activeContext(), std::move(paths)); }
    } restoreStorage;
    Host host;
    fake::setStoragePaths(game::activeContext(), std::get<game::StoragePaths>(game::system::storagePaths(host.ctx)));
    ASSERT_TRUE(game::isOk(host.app.start()));
    game::SessionState session;
    session.guard = fake::advanceWorldGuard(host.ctx, 0);
    session.inWorld = session.clientAvailable = session.playerAvailable = true;
    session.connectionId = 7;
    fake::emitSessionChanged(host.ctx, session);
    {
        auto binding = host.app.editorBinding();
        ASSERT_TRUE(binding.has_value());
        auto& recorder = binding->recorder;
        auto& replay = binding->replayer;
        auto update = [&] { fake::emitClientUpdate(host.ctx, {}); };
        std::string error;
        ASSERT_TRUE(recorder.startRecording(&error)) << error;
        EXPECT_FALSE(recorder.startRecording());
        update();
        EXPECT_TRUE(recorder.isRecording());
        EXPECT_EQ(host.mode(), PacketCaptureMode::Recording);
        ASSERT_TRUE(recorder.pause());
        update();
        EXPECT_TRUE(recorder.isPaused());
        EXPECT_EQ(host.mode(), PacketCaptureMode::Paused);
        ASSERT_TRUE(recorder.resume());
        update();
        EXPECT_EQ(host.mode(), PacketCaptureMode::Recording);
        recorder.discard();
        update();
        EXPECT_FALSE(recorder.isRecording());
        EXPECT_EQ(host.mode(), PacketCaptureMode::Passive);

        session.worldReady = session.readyToRender = session.networkReady = true;
        fake::emitSessionChanged(host.ctx, session);
        replay.enterLiveSession();
        ASSERT_TRUE(replay.isActive());
        update();
        EXPECT_EQ(host.mode(), PacketCaptureMode::ReplayRequests);
        replay.exitLiveSession();
        update();
        EXPECT_FALSE(replay.isActive());
        EXPECT_EQ(host.mode(), PacketCaptureMode::Passive);
    }
    host.finishStop();
}

TEST(PlaybackLifecycleTest, CapabilitiesGateCaptureAndLiveReplayUntilRestored) {
    Host host;
    auto const available = game::client::capabilities(host.ctx);
    auto disabled = available;
    disabled.packetCapture.available = false;
    disabled.packetCapture.reason = "capture disabled";
    fake::setCapabilities(host.ctx, disabled);
    ASSERT_TRUE(game::isOk(host.app.start()));
    EXPECT_EQ(host.mode(), PacketCaptureMode::Off);
    {
        auto binding = host.app.editorBinding();
        ASSERT_TRUE(binding.has_value());
        std::string error;
        EXPECT_FALSE(binding->recorder.startRecording(&error));
        EXPECT_NE(error.find("capture disabled"), std::string::npos);
        disabled.clientTick.available = false;
        fake::emitCapabilitiesChanged(host.ctx, disabled);
        binding->replayer.enterLiveSession();
        EXPECT_FALSE(binding->replayer.isActive());
    }
    fake::emitCapabilitiesChanged(host.ctx, available);
    EXPECT_TRUE(host.app.featureHost().isEnabled("packet_capture"));
    fake::emitClientUpdate(host.ctx, {});
    EXPECT_EQ(host.mode(), PacketCaptureMode::Passive);
    fake::emitCapabilitiesChanged(host.ctx, disabled);
    EXPECT_FALSE(host.app.featureHost().isEnabled("packet_capture"));
    fake::emitClientUpdate(host.ctx, {});
    EXPECT_EQ(host.mode(), PacketCaptureMode::Off);
    fake::emitCapabilitiesChanged(host.ctx, available);
    host.finishStop();
}

TEST(PlaybackLifecycleTest, RecordingIngressClosesBeforeProducerShutdownAndStaysClosed) {
    Host host;
    auto emit = [&] {
        static constexpr std::array<std::uint8_t, 3> bytes{'a', 'b', 'c'};
        fake::emitClientUpdate(host.ctx, {91});
        fake::emitDimensionTransitionPending(host.ctx, 2);
        fake::emitLocalViewFrame(host.ctx, 0.75f);
        fake::emitMemorySound(host.ctx, {{}, "chime", bytes});
    };
    ASSERT_TRUE(game::isOk(host.app.start()));
    fake::clearTrace(host.ctx);
    emit();
    auto const updates = fake::actions(host.ctx).updates;
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates.front().guard, host.guard());
    EXPECT_EQ(updates.front().steadyTimeNs, 91);
    Trace const ingress{"update", "dimensionPending", "localViewSample", "memorySound"};
    auto const trace = fake::traceSnapshot(host.ctx);
    for (auto const& event : ingress) EXPECT_EQ(std::ranges::count(trace, event), 1);
    EXPECT_TRUE(host.app.requestStop());
    EXPECT_EQ(host.app.state(), LifecycleState::Stopping);
    EXPECT_FALSE(host.app.editorBinding().has_value());
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Rejected);
    fake::clearTrace(host.ctx);
    emit();
    // Events are still installed, but the closed gate prevents any engine calls.
    EXPECT_EQ(fake::traceSnapshot(host.ctx), ingress);
    host.finishStop();
    fake::clearTrace(host.ctx);
    emit();
    EXPECT_TRUE(fake::traceSnapshot(host.ctx).empty());
}

TEST(PlaybackLifecycleTest, RestartRejectsExpiredWorldGuard) {
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start()));
    auto const first = host.guard();
    fake::emitClientUpdate(host.ctx, {1, first});
    host.finishStop();
    fake::reset(host.ctx);
    fake::setAllCapabilitiesAvailable(host.ctx, true);
    ASSERT_TRUE(game::isOk(host.app.start()));
    auto const second = host.guard();
    EXPECT_GT(second.generation, first.generation);
    EXPECT_EQ(host.app.generation(), 2u);
    EXPECT_EQ(codeOf(game::world::isWorldReady(host.ctx, first)), ErrorCode::StaleSession);
    EXPECT_EQ(host.guard(), second);
    fake::clearTrace(host.ctx);
    fake::emitClientUpdate(host.ctx, {2, first});
    EXPECT_TRUE(fake::traceSnapshot(host.ctx).empty());
    fake::emitClientUpdate(host.ctx, {3, second});
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(host.ctx), "update"), 1);
    host.finishStop();
}

TEST(PlaybackLifecycleTest, AdmissionGatingRejectsWhenNotRunning) {
    Host host;
    auto check = [&] {
        auto const guard = host.guard();
        auto const revision = game::client::capabilities(host.ctx).revision;
        fake::clearTrace(host.ctx);
        EXPECT_FALSE(host.app.editorBinding().has_value());
        EXPECT_FALSE(host.app.requestStop());
        host.app.draw({1280, 720}, 0.016f);
        fake::emitClientUpdate(host.ctx, {});
        fake::emitClientTick(host.ctx, {});
        fake::emitPacket(host.ctx, {});
        EXPECT_TRUE(fake::traceSnapshot(host.ctx).empty());
        EXPECT_EQ(host.guard(), guard);
        EXPECT_EQ(game::client::capabilities(host.ctx).revision, revision);
        host.expectSettled();
    };
    check();
    ASSERT_TRUE(game::isOk(host.app.start()));
    host.finishStop();
    check();
}

TEST(PlaybackLifecycleTest, ShutdownDrainsTasksAndAudioBeforeRenderOwnerReleasesFrames) {
    Trace events;
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start()));
    game::InputAuthorityState input;
    input.consumeAllInput = true;
    ASSERT_TRUE(game::isOk(game::view::setInputAuthority(host.ctx, input)));
    ASSERT_TRUE(game::isOk(game::audio::setMasterGain(host.ctx, 0.5f)));
    ASSERT_TRUE(game::isOk(game::client::postToGameThread(host.ctx, host.guard(), [] {}, [&](TaskOutcome result) {
        EXPECT_EQ(result, TaskOutcome::Shutdown);
        events.emplace_back("task");
    })));
    ASSERT_TRUE(game::isOk(game::render::requestFrameCapture(host.ctx, host.guard(), {}, [&](game::FrameCaptureReceipt receipt) {
        EXPECT_EQ(receipt.error.code, ErrorCode::Cancelled);
        events.emplace_back("frame");
    })));
    ASSERT_TRUE(game::isOk(game::audio::startCapture(host.ctx, [](game::AudioChunk) {}, [&](game::AudioReceipt receipt) {
        EXPECT_EQ(receipt.outcome, TaskOutcome::Executed);
        events.emplace_back("audio");
    })));
    fake::clearTrace(host.ctx);
    EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Busy);
    EXPECT_EQ(events, (Trace{"task", "audio"}));
    host.finishStop();
    EXPECT_EQ(events, (Trace{"task", "audio", "frame"}));
    Trace const ordered{"setPacketCaptureMode", "uninstallEvents", "stopCapture", "drainReceipts",
                        "setInputAuthority", "releaseRenderResources", "releaseAudioResources"};
    auto const trace = fake::traceSnapshot(host.ctx);
    auto cursor = trace.begin();
    for (auto const& step : ordered) {
        cursor = std::find(cursor, trace.end(), step);
        ASSERT_TRUE(cursor != trace.end());
        ++cursor;
    }
}

TEST(PlaybackLifecycleTest, CallbackInitiatedStopDefersUntilTaskReturns) {
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start()));
    int calls = 0;
    auto stopInside = [&] {
        ++calls;
        EXPECT_TRUE(host.app.requestStop());
        EXPECT_EQ(host.app.state(), LifecycleState::Stopping);
        EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Busy);
        EXPECT_EQ(host.app.state(), LifecycleState::StoppingDeferred);
        EXPECT_FALSE(host.app.renderReleaseRequested());
        EXPECT_FALSE(host.app.editorBinding().has_value());
    };
    ASSERT_TRUE(game::isOk(game::client::postToGameThread(host.ctx, host.guard(), stopInside, {})));
    ASSERT_TRUE(fake::runNextTask(host.ctx));
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Rejected);
    host.finishStop();
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(host.ctx), "uninstallEvents"), 2);
    ASSERT_TRUE(game::isOk(host.app.start()));
    EXPECT_EQ(host.app.generation(), 2u);
    host.finishStop();
}

TEST(PlaybackLifecycleTest, CrossThreadStopDefersWhileCallbackIsInFlight) {
    std::promise<void> entered, release;
    auto gate = release.get_future();
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start()));
    auto block = [&] { entered.set_value(); gate.wait(); };
    ASSERT_TRUE(game::isOk(game::client::postToGameThread(host.ctx, host.guard(), block, {})));
    auto task = std::async(std::launch::async, [&] { return fake::runNextTask(host.ctx); });
    auto const ready = entered.get_future().wait_for(std::chrono::seconds(5));
    if (ready != std::future_status::ready) release.set_value();
    ASSERT_EQ(ready, std::future_status::ready);
    auto stop = std::async(std::launch::async, [&] { return host.app.stop(); });
    auto const waiting = stop.wait_for(std::chrono::seconds(5));
    auto const inFlight = fake::inFlightCallbackCount(host.ctx);
    release.set_value();
    EXPECT_TRUE(task.get());
    EXPECT_EQ(waiting, std::future_status::ready);
    EXPECT_EQ(inFlight, 1u);
    EXPECT_EQ(codeOf(stop.get()), ErrorCode::Busy);
    EXPECT_EQ(host.app.state(), LifecycleState::StoppingDeferred);
    EXPECT_FALSE(host.app.renderReleaseRequested());
    host.finishStop();
}

TEST(PlaybackLifecycleTest, QueueEvictionAndShutdownDrainSettleExactlyOnce) {
    std::array<std::vector<TaskOutcome>, 4> tasks;
    std::array<std::vector<ErrorCode>, 4> frames;
    int runs = 0;
    Host host;
    fake::setMaxPendingTasks(host.ctx, 2);
    fake::setMaxPendingCaptures(host.ctx, 2);
    ASSERT_TRUE(game::isOk(host.app.start()));
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        auto task = game::client::postToGameThread(host.ctx, host.guard(), [&] { ++runs; },
                                                  [&, i](TaskOutcome result) { tasks[i].push_back(result); });
        auto frame = game::render::requestFrameCapture(host.ctx, host.guard(), {}, [&, i](game::FrameCaptureReceipt receipt) {
            frames[i].push_back(receipt.error.code);
        });
        ASSERT_TRUE(game::isOk(task));
        ASSERT_TRUE(game::isOk(frame));
    }
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(tasks[i], std::vector<TaskOutcome>{TaskOutcome::Evicted});
        EXPECT_EQ(frames[i], std::vector<ErrorCode>{ErrorCode::Evicted});
        EXPECT_TRUE(tasks[i + 2].empty());
        EXPECT_TRUE(frames[i + 2].empty());
    }
    host.finishStop();
    EXPECT_TRUE(game::isOk(host.app.stop()));
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        EXPECT_EQ(tasks[i], std::vector<TaskOutcome>{i < 2 ? TaskOutcome::Evicted : TaskOutcome::Shutdown});
        EXPECT_EQ(frames[i], std::vector<ErrorCode>{i < 2 ? ErrorCode::Evicted : ErrorCode::Cancelled});
    }
    EXPECT_EQ(runs, 0);
}

TEST(PlaybackLifecycleTest, FailedRenderReleaseRetriesWithoutRepeatingShutdown) {
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start()));
    fake::clearTrace(host.ctx);
    host.app.renderReleased(game::okStatus());
    EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Busy);
    ASSERT_TRUE(host.app.renderReleaseRequested());
    fake::failNextCall(host.ctx, "releaseRenderResources");
    host.app.renderReleased(game::render::releaseRenderResources(host.ctx));
    EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Failed);
    EXPECT_TRUE(host.app.renderReleaseRequested());
    EXPECT_EQ(host.app.state(), LifecycleState::StoppingDeferred);
    host.finishStop();
    auto const trace = fake::traceSnapshot(host.ctx);
    EXPECT_EQ(std::ranges::count(trace, "uninstallEvents"), 1);
    EXPECT_EQ(std::ranges::count(trace, "drainReceipts"), 1);
    EXPECT_EQ(std::ranges::count(trace, "releaseRenderResources"), 2);
    EXPECT_EQ(std::ranges::count(trace, "releaseAudioResources"), 1);
}

TEST(PlaybackLifecycleTest, AbruptExitClosesAdmissionWithoutBlockingShutdown) {
    Host host;
    ASSERT_TRUE(game::isOk(host.app.start()));
    fake::clearTrace(host.ctx);
    host.app.releaseForAbruptExit();
    EXPECT_TRUE(host.app.isStopping());
    EXPECT_FALSE(host.app.editorBinding().has_value());
    EXPECT_FALSE(host.app.renderReleaseRequested());
    EXPECT_EQ(codeOf(host.app.stop()), ErrorCode::Rejected);
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Rejected);
    fake::emitClientTick(host.ctx, {});
    fake::emitClientUpdate(host.ctx, {});
    EXPECT_EQ(fake::traceSnapshot(host.ctx), (Trace{"tick", "update"}));
}

TEST(PlaybackLifecycleTest, FailedInstallLeavesExistingOwnerAndGenerationIntact) {
    Host host;
    int ticks = 0;
    game::Events events;
    events.tick = [&](auto const&) { ++ticks; };
    ASSERT_TRUE(game::isOk(game::client::installEvents(host.ctx, std::move(events))));
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Busy);
    host.expectSettled();
    EXPECT_EQ(host.app.generation(), 0u);
    fake::emitClientTick(host.ctx, {});
    EXPECT_EQ(ticks, 1);
    ASSERT_TRUE(game::isOk(game::client::uninstallEvents(host.ctx)));
    ASSERT_TRUE(game::isOk(host.app.start()));
    EXPECT_EQ(host.app.generation(), 1u);
    host.finishStop();
}

TEST(PlaybackLifecycleTest, CaptureStartupFailureRollsBackBeforeRestart) {
    Host host;
    fake::failNextCall(host.ctx, "setPacketCaptureMode");
    EXPECT_EQ(codeOf(host.app.start()), ErrorCode::Failed);
    EXPECT_EQ(host.app.generation(), 0u);
    EXPECT_FALSE(host.app.editorBinding().has_value());
    EXPECT_TRUE(host.app.isStopping());
    host.finishStop();
    ASSERT_TRUE(game::isOk(host.app.start()));
    EXPECT_EQ(host.app.generation(), 1u);
    host.finishStop();
}
} // namespace

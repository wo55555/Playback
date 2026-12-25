#include "fakes/FakeGame.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/ClientTickDeduplicator.h"
#include "playback/core/recording/DeferredSensitivePacketQueue.h"
#include "playback/core/recording/DimensionTransitionStaging.h"
#include "playback/core/recording/EntityDeltaTracker.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/LocalViewTracker.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/ModDataRecorder.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingCommandFlow.h"
#include "playback/core/recording/RecordingNaming.h"
#include "playback/core/recording/RecordingSnapshotReadiness.h"
#include "playback/core/recording/TerrainReconstruction.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/core/protocol/PacketCodec.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::recording {
namespace {

struct CommandRecorder {
    enum class State { Idle, Recording, Paused, Pending };
    enum class Call { None, Start, TogglePause, Save, Finish, Discard };

    State       state;
    bool        ok{true};
    std::string startError;
    Call        call{Call::None};

    bool isActive() const { return state == State::Recording || state == State::Paused; }
    bool hasPendingRecording() const { return state == State::Pending; }
    bool invoke(Call next) {
        EXPECT_EQ(call, Call::None);
        call = next;
        return ok;
    }
    bool startRecording(std::string* error) {
        if (!ok) *error = startError;
        return invoke(Call::Start);
    }
    bool togglePause() { return invoke(Call::TogglePause); }
    bool stopAndSave() { return invoke(Call::Save); }
    bool finishToPending() { return invoke(Call::Finish); }
    void discard() { invoke(Call::Discard); }
};

TEST(RecordingCommandFlowTest, RoutesCommandsForEveryStateAndDialogPolicy) {
    using State   = CommandRecorder::State;
    using Call    = CommandRecorder::Call;
    using Command = RecordingCommand;
    using Dialog  = RecordingDialogAction;

    for (bool dialogs : {false, true}) {
        for (bool reopen : {false, true}) {
            RecordingCommandOptions const options{.dialogsAvailable = dialogs, .openPendingSaveOnToggle = reopen};
            auto const check = [&](State state, Command command, Call call, Dialog dialog, bool handled = true) {
                for (bool ok : {false, true}) {
                    CommandRecorder recorder{state, ok, "start failed"};
                    auto const      result = executeRecordingCommand(recorder, command, options);
                    bool const      success = handled && (ok || call == Call::None || call == Call::Discard);
                    EXPECT_EQ(recorder.call, call);
                    EXPECT_EQ(result.handled, handled);
                    EXPECT_EQ(result.succeeded, success);
                    EXPECT_EQ(result.dialog, success ? dialog : Dialog::None);
                    EXPECT_EQ(result.error, call == Call::Start && !ok ? recorder.startError : std::string{});
                }
            };

            check(State::Idle, Command::Toggle, Call::Start, Dialog::None);
            if (reopen) check(State::Pending, Command::Toggle, Call::None, Dialog::SaveName);
            else check(State::Pending, Command::Toggle, Call::Start, Dialog::None);
            for (auto state : {State::Idle, State::Pending}) {
                check(state, Command::Finish, Call::None, Dialog::None, false);
                check(state, Command::Cancel, Call::None, Dialog::None, false);
            }
            for (auto state : {State::Recording, State::Paused}) {
                check(state, Command::Toggle, Call::TogglePause, Dialog::None);
                if (dialogs) {
                    check(state, Command::Finish, Call::Finish, Dialog::SaveName);
                    check(state, Command::Cancel, Call::None, Dialog::ConfirmCancel);
                } else {
                    check(state, Command::Finish, Call::Save, Dialog::None);
                    check(state, Command::Cancel, Call::Discard, Dialog::None);
                }
            }
        }
    }
}

TEST(RecordingCommandFlowTest, ReportsStartFailureEvenWithoutAnErrorMessage) {
    CommandRecorder recorder{CommandRecorder::State::Idle, false, {}};
    auto const      result = executeRecordingCommand(recorder, RecordingCommand::Toggle);
    EXPECT_EQ(recorder.call, CommandRecorder::Call::Start);
    EXPECT_TRUE(result.handled);
    EXPECT_FALSE(result.succeeded);
    EXPECT_TRUE(result.error.empty());
}

TEST(ModDataRecorderTest, RecordsStateAndEventChannelsWithSequentialChunkIds) {
    // Arrange
    ModDataRecorder              recorder;
    std::array<uint8_t, 3> const statePayload1{1u, 2u, 3u};
    std::array<uint8_t, 2> const eventPayload{4u, 5u};
    std::array<uint8_t, 1> const statePayload2{9u};
    constexpr int64_t            kLocalPlayerRuntimeId = 100;
    constexpr int64_t            kRemoteActorRuntimeId = 200;

    // Act
    recorder.notifyChunkOpened();
    EXPECT_TRUE(recorder.record(
        "mod:state",
        ModDataRecorder::kChannelKindState,
        1u,
        kLocalPlayerRuntimeId,
        kLocalPlayerRuntimeId,
        statePayload1
    ));
    EXPECT_TRUE(recorder.record("mod:event", 1u, 2u, kRemoteActorRuntimeId, kLocalPlayerRuntimeId, eventPayload));
    EXPECT_TRUE(recorder.record(
        "mod:state",
        ModDataRecorder::kChannelKindState,
        1u,
        kRemoteActorRuntimeId,
        kLocalPlayerRuntimeId,
        statePayload2
    ));

    auto const batch1 = recorder.takePendingBatch();
    EXPECT_TRUE(recorder.record(
        "mod:state",
        ModDataRecorder::kChannelKindState,
        1u,
        kRemoteActorRuntimeId,
        kLocalPlayerRuntimeId,
        statePayload2
    ));
    auto const batch2 = recorder.takePendingBatch();

    // Assert
    ASSERT_EQ(batch1.dictEntries.size(), 2u);
    EXPECT_EQ(batch1.dictEntries[0].channelId, 1u);
    EXPECT_EQ(batch1.dictEntries[0].kind, 0u);
    EXPECT_EQ(batch1.dictEntries[0].version, 1u);
    EXPECT_EQ(batch1.dictEntries[0].name, "mod:state");

    EXPECT_EQ(batch1.dictEntries[1].channelId, 2u);
    EXPECT_EQ(batch1.dictEntries[1].kind, 1u);
    EXPECT_EQ(batch1.dictEntries[1].version, 2u);
    EXPECT_EQ(batch1.dictEntries[1].name, "mod:event");

    ASSERT_EQ(batch1.entries.size(), 3u);
    EXPECT_EQ(batch1.entries[0].channelId, 1u);
    EXPECT_TRUE(batch1.entries[0].isLocalPlayer);
    EXPECT_EQ(batch1.entries[0].actorRuntimeId, 0);
    EXPECT_EQ(batch1.entries[0].payload, (std::vector<uint8_t>{1u, 2u, 3u}));

    EXPECT_EQ(batch1.entries[1].channelId, 2u);
    EXPECT_FALSE(batch1.entries[1].isLocalPlayer);
    EXPECT_EQ(batch1.entries[1].actorRuntimeId, kRemoteActorRuntimeId);
    EXPECT_EQ(batch1.entries[1].payload, (std::vector<uint8_t>{4u, 5u}));

    EXPECT_EQ(batch1.entries[2].channelId, 1u);
    EXPECT_FALSE(batch1.entries[2].isLocalPlayer);
    EXPECT_EQ(batch1.entries[2].actorRuntimeId, kRemoteActorRuntimeId);
    EXPECT_EQ(batch1.entries[2].payload, (std::vector<uint8_t>{9u}));

    EXPECT_TRUE(batch2.dictEntries.empty());
    ASSERT_EQ(batch2.entries.size(), 1u);
    EXPECT_EQ(batch2.entries[0].channelId, 1u);
    EXPECT_TRUE(recorder.takePendingBatch().entries.empty());
}

TEST(ModDataRecorderTest, UpsertsStateBaselinesAndReemitsAfterReset) {
    // Arrange
    ModDataRecorder              recorder;
    std::array<uint8_t, 1> const v1Payload{10u};
    std::array<uint8_t, 2> const v2Payload{20u, 21u};
    std::array<uint8_t, 1> const eventPayload{99u};

    recorder.notifyChunkOpened();
    EXPECT_TRUE(recorder.record("mod:hp", ModDataRecorder::kChannelKindState, 1u, 10, 10, v1Payload));
    EXPECT_TRUE(recorder.record("mod:hp", ModDataRecorder::kChannelKindState, 2u, 10, 10, v2Payload));
    EXPECT_TRUE(recorder.record("mod:fx", 1u, 1u, 10, 10, eventPayload));
    (void)recorder.takePendingBatch();

    // Act
    recorder.resetChunkDictionary();
    auto const snapshot = recorder.buildSnapshotBaselines();

    // Assert
    ASSERT_EQ(snapshot.dictEntries.size(), 1u);
    EXPECT_EQ(snapshot.dictEntries[0].channelId, 1u);
    EXPECT_EQ(snapshot.dictEntries[0].kind, 0u);
    EXPECT_EQ(snapshot.dictEntries[0].version, 2u);
    EXPECT_EQ(snapshot.dictEntries[0].name, "mod:hp");

    ASSERT_EQ(snapshot.entries.size(), 1u);
    EXPECT_EQ(snapshot.entries[0].channelId, 1u);
    EXPECT_TRUE(snapshot.entries[0].isLocalPlayer);
    EXPECT_EQ(snapshot.entries[0].actorRuntimeId, 0);
    EXPECT_EQ(snapshot.entries[0].payload, (std::vector<uint8_t>{20u, 21u}));

    recorder.clear();
    EXPECT_TRUE(recorder.buildSnapshotBaselines().entries.empty());
    EXPECT_TRUE(recorder.takePendingBatch().entries.empty());
}

TEST(ModDataRecorderTest, StoresPreSnapshotStateAsBaselineOnly) {
    // Arrange
    ModDataRecorder              recorder;
    std::array<uint8_t, 2> const earlyState{7u, 8u};
    std::array<uint8_t, 1> const laterState{9u};
    std::array<uint8_t, 1> const eventPayload{4u};

    // Act: state recorded before any chunk is open is retained only as the next baseline.
    EXPECT_TRUE(recorder.record("mod:hp", 0u, 1u, 10, 10, earlyState));
    EXPECT_TRUE(recorder.record("mod:fx", 1u, 1u, 10, 10, eventPayload));
    auto const beforeOpen = recorder.takePendingBatch();

    recorder.resetChunkDictionary();
    auto const firstSnapshot = recorder.buildSnapshotBaselines();

    recorder.notifyChunkOpened();
    EXPECT_TRUE(recorder.record("mod:hp", 0u, 2u, 10, 10, laterState));
    auto const duringChunk = recorder.takePendingBatch();

    recorder.notifyChunkClosed();
    recorder.resetChunkDictionary();
    auto const nextSnapshot = recorder.buildSnapshotBaselines();

    // Assert
    ASSERT_EQ(beforeOpen.dictEntries.size(), 1u);
    EXPECT_EQ(beforeOpen.dictEntries[0].kind, 1u);
    EXPECT_EQ(beforeOpen.dictEntries[0].name, "mod:fx");
    ASSERT_EQ(beforeOpen.entries.size(), 1u);
    EXPECT_EQ(beforeOpen.entries[0].payload, (std::vector<uint8_t>{4u}));

    ASSERT_EQ(firstSnapshot.dictEntries.size(), 1u);
    EXPECT_EQ(firstSnapshot.dictEntries[0].kind, 0u);
    EXPECT_EQ(firstSnapshot.dictEntries[0].version, 1u);
    EXPECT_EQ(firstSnapshot.dictEntries[0].name, "mod:hp");
    ASSERT_EQ(firstSnapshot.entries.size(), 1u);
    EXPECT_EQ(firstSnapshot.entries[0].payload, (std::vector<uint8_t>{7u, 8u}));

    ASSERT_EQ(duringChunk.entries.size(), 1u);
    EXPECT_EQ(duringChunk.dictEntries[0].kind, 0u);
    EXPECT_EQ(duringChunk.entries[0].payload, (std::vector<uint8_t>{9u}));

    ASSERT_EQ(nextSnapshot.entries.size(), 1u);
    EXPECT_EQ(nextSnapshot.dictEntries[0].kind, 0u);
    EXPECT_EQ(nextSnapshot.dictEntries[0].version, 2u);
    EXPECT_EQ(nextSnapshot.entries[0].payload, (std::vector<uint8_t>{9u}));
}

TEST(ModDataRecorderTest, RejectsInvalidNamesKindsAndPayloads) {
    // Arrange
    ModDataRecorder              recorder;
    std::array<uint8_t, 1> const smallPayload{1u};
    std::string const            maxName(ModDataRecorder::kMaxChannelNameLength, 'a');
    std::string const            oversizedName(ModDataRecorder::kMaxChannelNameLength + 1u, 'a');
    std::vector<uint8_t> const   oversizedPayload(ModDataRecorder::kMaxPayloadSize + 1u, 0u);

    // Act & Assert
    EXPECT_FALSE(recorder.record("", 0u, 1u, 1, 1, smallPayload));
    EXPECT_FALSE(recorder.record(oversizedName, 0u, 1u, 1, 1, smallPayload));
    EXPECT_FALSE(recorder.record("mod:badkind", core::format::MaxModChannelKind + 1u, 1u, 1, 1, smallPayload));
    EXPECT_FALSE(recorder.record("mod:big", 0u, 1u, 1, 1, oversizedPayload));
    recorder.notifyChunkOpened();
    EXPECT_TRUE(recorder.record(maxName, 0u, 1u, 1, 1, smallPayload));
    EXPECT_EQ(recorder.takePendingBatch().entries.size(), 1u);
}

TEST(MemorySoundRecorderTest, DeduplicatesIdenticalBlobsByContentHash) {
    // Arrange
    MemorySoundRecorder recorder;
    std::string const   blob = "RIFFdata1234";

    // Act
    recorder.record("sound.one", blob.data(), blob.size(), true, 1.0f, 16.0f, 0.8f, 1.1f, false, false);
    recorder.record("sound.two", blob.data(), blob.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, true, true);
    auto const events = recorder.takePending();

    // Assert
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].soundName, "sound.one");
    EXPECT_EQ(events[0].blob, blob);
    EXPECT_NE(events[0].contentHash, 0u);
    EXPECT_TRUE(events[0].is3D);
    EXPECT_FLOAT_EQ(events[0].minDistance, 1.0f);
    EXPECT_FLOAT_EQ(events[0].maxDistance, 16.0f);
    EXPECT_FLOAT_EQ(events[0].volume, 0.8f);
    EXPECT_FLOAT_EQ(events[0].pitch, 1.1f);
    EXPECT_FALSE(events[0].useLegacyMaxDistance);
    EXPECT_FALSE(events[0].isTTS);

    EXPECT_EQ(events[1].soundName, "sound.two");
    EXPECT_TRUE(events[1].blob.empty());
    EXPECT_EQ(events[1].contentHash, events[0].contentHash);
    EXPECT_TRUE(events[1].useLegacyMaxDistance);
    EXPECT_TRUE(events[1].isTTS);

    EXPECT_TRUE(recorder.takePending().empty());
}

TEST(MemorySoundRecorderTest, DropsClipWhenRecordingStopsUnderTheLock) {
    // Arrange
    MemorySoundRecorder recorder;
    std::string const   blob = "RIFFdata1234";
    std::atomic<bool>   recording{true};

    // Act: the stop decision is observed after the recorder lock is held.
    recorder
        .record("sound.stop", blob.data(), blob.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false, [&recording]() {
            recording.store(false, std::memory_order_release);
            return false;
        });
    recorder.record("sound.keep", blob.data(), blob.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false, []() {
        return true;
    });
    auto const events = recorder.takePending();

    // Assert
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].soundName, "sound.keep");
    EXPECT_EQ(events[0].blob, blob);
    EXPECT_FALSE(recording.load(std::memory_order_acquire));
}

TEST(MemorySoundRecorderTest, AssignsDistinctHashesAndClearResetsHistory) {
    // Arrange
    MemorySoundRecorder recorder;
    std::string const   blobA = "sound-alpha";
    std::string const   blobB = "sound-beta";

    // Act
    recorder.record("ignored.null", nullptr, 4u, false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    recorder.record("ignored.empty", blobA.data(), 0u, false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    recorder.record("a", blobA.data(), blobA.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    recorder.record("b", blobB.data(), blobB.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    auto const first = recorder.takePending();

    recorder.clear();
    recorder.record("a.again", blobA.data(), blobA.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    auto const afterClear = recorder.takePending();

    // Assert
    ASSERT_EQ(first.size(), 2u);
    EXPECT_NE(first[0].contentHash, first[1].contentHash);
    EXPECT_EQ(first[0].blob, blobA);
    EXPECT_EQ(first[1].blob, blobB);

    ASSERT_EQ(afterClear.size(), 1u);
    EXPECT_EQ(afterClear[0].contentHash, first[0].contentHash);
    EXPECT_EQ(afterClear[0].blob, blobA);
}

TEST(MemorySoundRecorderTest, DiscardPendingRollsBackHashesForUnflushedBlobs) {
    // Arrange
    MemorySoundRecorder recorder;
    std::string const   blob = "sound-unflushed";

    // Act
    recorder.record("sound.discarded", blob.data(), blob.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    recorder.discardPending();

    EXPECT_TRUE(recorder.takePending().empty());

    recorder.record("sound.replayed", blob.data(), blob.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    auto const events = recorder.takePending();

    // Assert
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].soundName, "sound.replayed");
    EXPECT_EQ(events[0].blob, blob);
}

TEST(MemorySoundRecorderTest, DiscardPendingPreservesHashesForAlreadyFlushedBlobs) {
    // Arrange
    MemorySoundRecorder recorder;
    std::string const   flushedBlob   = "sound-flushed";
    std::string const   unflushedBlob = "sound-unflushed";

    recorder
        .record("sound.flushed", flushedBlob.data(), flushedBlob.size(), false, 0.0f, 0.0f, 1.0f, 1.0f, false, false);
    auto const flushed = recorder.takePending();
    ASSERT_EQ(flushed.size(), 1u);
    ASSERT_EQ(flushed[0].blob, flushedBlob);

    // Act: replay the already-flushed sound (empty blob in mPending) alongside a new unflushed sound, then discard.
    recorder.record(
        "sound.flushed.again",
        flushedBlob.data(),
        flushedBlob.size(),
        false,
        0.0f,
        0.0f,
        1.0f,
        1.0f,
        false,
        false
    );
    recorder.record(
        "sound.new.discarded",
        unflushedBlob.data(),
        unflushedBlob.size(),
        false,
        0.0f,
        0.0f,
        1.0f,
        1.0f,
        false,
        false
    );
    recorder.discardPending();

    recorder.record(
        "sound.flushed.later",
        flushedBlob.data(),
        flushedBlob.size(),
        false,
        0.0f,
        0.0f,
        1.0f,
        1.0f,
        false,
        false
    );
    recorder.record(
        "sound.new.later",
        unflushedBlob.data(),
        unflushedBlob.size(),
        false,
        0.0f,
        0.0f,
        1.0f,
        1.0f,
        false,
        false
    );
    auto const afterDiscard = recorder.takePending();

    // Assert: flushed hash remains deduplicated, while the unflushed hash was rolled back.
    ASSERT_EQ(afterDiscard.size(), 2u);
    EXPECT_EQ(afterDiscard[0].soundName, "sound.flushed.later");
    EXPECT_EQ(afterDiscard[0].contentHash, flushed[0].contentHash);
    EXPECT_TRUE(afterDiscard[0].blob.empty());

    EXPECT_EQ(afterDiscard[1].soundName, "sound.new.later");
    EXPECT_EQ(afterDiscard[1].blob, unflushedBlob);
}

TEST(LocalViewTrackerTest, CapturesCurvedSubTickFramesAndUpdatesCounters) {
    // Arrange
    LocalViewTracker tracker;
    tracker.configureRate(60);
    EXPECT_EQ(tracker.sampleRate(), 60);

    // Act: first tick seeds mPrevious, second tick records curved sub-tick motion.
    tracker.recordFrame(0.5f, 0.0f, 0.0f);
    auto const seedSamples = tracker.takeTickSamples(0.0f, 0.0f);

    tracker.recordFrame(0.33f, 12.0f, 24.0f);
    tracker.recordFrame(0.67f, 12.0f, 24.0f);
    auto const curvedSamples = tracker.takeTickSamples(0.0f, 0.0f);

    // Assert
    EXPECT_TRUE(seedSamples.empty());
    ASSERT_EQ(curvedSamples.size(), 2u);
    EXPECT_FLOAT_EQ(curvedSamples[0].pitch, 12.0f);
    EXPECT_FLOAT_EQ(curvedSamples[0].yaw, 24.0f);
    EXPECT_EQ(tracker.recordedTicks(), 1u);
    EXPECT_EQ(tracker.recordedSamples(), 2u);
}

TEST(LocalViewTrackerTest, FiltersFlatMotionAndRespectsDefaultRate) {
    // Arrange
    LocalViewTracker tracker;
    tracker.configureRate(60);
    (void)tracker.takeTickSamples(0.0f, 0.0f);

    // Act: exact linear midpoint between (0, 0) and (10, 20) is not curved.
    tracker.recordFrame(0.5f, 5.0f, 10.0f);
    auto const flatSamples = tracker.takeTickSamples(10.0f, 20.0f);

    tracker.configureRate(LocalViewTracker::kDefaultSampleRate);
    tracker.recordFrame(0.5f, 45.0f, 45.0f);
    auto const defaultRateSamples = tracker.takeTickSamples(0.0f, 0.0f);

    // Assert
    EXPECT_TRUE(flatSamples.empty());
    EXPECT_TRUE(defaultRateSamples.empty());
    EXPECT_EQ(tracker.recordedTicks(), 0u);
    EXPECT_EQ(tracker.recordedSamples(), 0u);
}

TEST(LocalViewTrackerTest, MissingPlayerFrameKeepsBufferAndPreviousAndOnlyMarksGap) {
    // Arrange: a seeded previous sample plus a curved frame still sitting in the buffer.
    LocalViewTracker tracker;
    tracker.configureRate(60);
    (void)tracker.takeTickSamples(1.0f, 2.0f);
    tracker.recordFrame(0.5f, 30.0f, 60.0f);

    // Act: the local player is missing for one frame, then returns on the next tick.
    tracker.noteMissingPlayerFrame();
    auto const afterGap = tracker.takeTickSamples(1.0f, 2.0f);

    tracker.recordFrame(0.5f, 40.0f, 80.0f);
    auto const afterRecovery = tracker.takeTickSamples(1.0f, 2.0f);

    // Assert: the gapped tick writes nothing, and the previous sample is still the seeded one,
    // so the next curved tick is recorded instead of being treated as a fresh seed.
    EXPECT_TRUE(afterGap.empty());
    ASSERT_EQ(afterRecovery.size(), 1u);
    EXPECT_FLOAT_EQ(afterRecovery[0].pitch, 40.0f);
    EXPECT_FLOAT_EQ(afterRecovery[0].yaw, 80.0f);
    EXPECT_EQ(tracker.recordedTicks(), 1u);
}

TEST(LocalViewTrackerTest, DiscardFramesDropsBufferedFrames) {
    // Arrange
    LocalViewTracker tracker;
    tracker.configureRate(80);
    (void)tracker.takeTickSamples(0.0f, 0.0f);
    tracker.recordFrame(0.5f, 15.0f, 30.0f);

    // Act
    tracker.discardFrames();
    auto const afterDiscard = tracker.takeTickSamples(0.0f, 0.0f);

    // Assert
    EXPECT_TRUE(afterDiscard.empty());
    EXPECT_EQ(tracker.recordedTicks(), 0u);
    EXPECT_EQ(tracker.recordedSamples(), 0u);
}

TEST(EntityMovementTrackerTest, EmitsNewSuppressesUnchangedAndDetectsBitwiseChanges) {
    // Arrange
    EntityMovementTracker          tracker;
    core::format::EntityMoveSample e1{
        .actorUniqueId = 1,
        .x             = 1.0f,
        .y             = 2.0f,
        .z             = 3.0f,
        .pitch         = 0.0f,
        .yaw           = 90.0f,
        .headYaw       = 90.0f,
        .bodyYaw       = 90.0f,
        .onGround      = true,
        .isPlayer      = false,
    };
    core::format::EntityMoveSample e2{
        .actorUniqueId = 2,
        .x             = +0.0f,
        .y             = 5.0f,
        .z             = 6.0f,
        .pitch         = 0.0f,
        .yaw           = 0.0f,
        .headYaw       = 0.0f,
        .bodyYaw       = 0.0f,
        .onGround      = false,
        .isPlayer      = true,
    };

    // Act
    auto const tick1 = tracker.filterChanged(std::array{e1, e2});
    auto const tick2 = tracker.filterChanged(std::array{e1, e2});

    e1.onGround      = false;
    auto const tick3 = tracker.filterChanged(std::array{e1, e2});

    e2.x             = -0.0f;
    auto const tick4 = tracker.filterChanged(std::array{e1, e2});

    // Assert
    EXPECT_EQ(tick1.size(), 2u);
    EXPECT_TRUE(tick2.empty());

    ASSERT_EQ(tick3.size(), 1u);
    EXPECT_EQ(tick3[0].actorUniqueId, 1);
    EXPECT_FALSE(tick3[0].onGround);

    ASSERT_EQ(tick4.size(), 1u);
    EXPECT_EQ(tick4[0].actorUniqueId, 2);
}

TEST(EntityMovementTrackerTest, DropsDespawnedEntitiesSoReappearingEmitsAgain) {
    // Arrange
    EntityMovementTracker                tracker;
    core::format::EntityMoveSample const entity{.actorUniqueId = 42, .x = 1.0f, .y = 64.0f, .z = -3.0f};

    // Act
    auto const initial    = tracker.filterChanged(std::array{entity});
    auto const despawned  = tracker.filterChanged({});
    auto const reappeared = tracker.filterChanged(std::array{entity});
    tracker.clear();
    auto const afterClear = tracker.filterChanged(std::array{entity});

    // Assert
    EXPECT_EQ(initial.size(), 1u);
    EXPECT_TRUE(despawned.empty());
    ASSERT_EQ(reappeared.size(), 1u);
    EXPECT_EQ(reappeared[0].actorUniqueId, 42);
    ASSERT_EQ(afterClear.size(), 1u);
    EXPECT_EQ(afterClear[0].actorUniqueId, 42);
}

TEST(RecordingNamingTest, SanitizesInvalidCharactersAndFallsBackToReplay) {
    // Arrange & Act & Assert
    EXPECT_EQ(sanitizeReplayFileName("a<b>c:d\"e/f\\g|h?i*j"), "a_b_c_d_e_f_g_h_i_j");
    EXPECT_EQ(
        sanitizeReplayFileName(
            "ctrl\x01"
            "char"
        ),
        "ctrl_char"
    );
    EXPECT_EQ(sanitizeReplayFileName("valid_name...   "), "valid_name");
    EXPECT_EQ(sanitizeReplayFileName(""), "replay");
    EXPECT_EQ(sanitizeReplayFileName("..."), "replay");
    EXPECT_EQ(sanitizeReplayFileName("   "), "replay");
}

TEST(RecordingNamingTest, FormatTimestampNameMatchesIsoLikeFilenamePattern) {
    // Arrange & Act
    std::string const ts = formatTimestampName();

    // Assert: YYYY-MM-DDTHH-MM-SS
    ASSERT_EQ(ts.size(), 19u);
    EXPECT_EQ(ts[4], '-');
    EXPECT_EQ(ts[7], '-');
    EXPECT_EQ(ts[10], 'T');
    EXPECT_EQ(ts[13], '-');
    EXPECT_EQ(ts[16], '-');
    for (std::size_t i = 0; i < ts.size(); ++i) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16) {
            continue;
        }
        EXPECT_GE(ts[i], '0');
        EXPECT_LE(ts[i], '9');
    }
}

[[nodiscard]] std::string startGamePayload(float x, float y, float z, float pitch = 0.0f, float yaw = 90.0f) {
    core::format::ByteBuffer buf;
    buf.writeVarInt64(42);
    buf.writeUnsignedVarInt64(7ULL);
    buf.writeVarInt(1);
    buf.writeFloat(x);
    buf.writeFloat(y);
    buf.writeFloat(z);
    buf.writeFloat(pitch);
    buf.writeFloat(yaw);
    return std::string(buf.view());
}

[[nodiscard]] std::string subChunkPacketPayload(bool cacheEnabled, int32_t dimensionId) {
    core::format::ByteBuffer buf;
    buf.writeBool(cacheEnabled);
    buf.writeVarInt(dimensionId);
    return std::string(buf.view());
}

[[nodiscard]] std::string
buildPlayerListAddPayload(std::array<uint8_t, 16> const& uuid, int64_t uniqueId, std::string_view name) {
    core::format::ByteBuffer buf;
    buf.writeUnsignedVarInt(1u);
    buf.writeByte(1u);
    buf.writeByte(0u);
    buf.write(uuid.data(), uuid.size());
    buf.writeVarInt64(uniqueId);
    buf.writeString(name);
    return std::string(buf.view());
}

TEST(DeferredSensitivePacketQueueTest, PassesUnrelatedAndRemotePacketsAndDropsFailedOrUnsupportedPackets) {
    using Decision = SensitivePacketDecision;
    DeferredSensitivePacketQueue queue;
    protocol::LocalPlayerRemapSpec  spec;
    spec.sourceUniqueId   = 42;
    spec.targetUniqueId   = 7;
    auto const  id        = protocol::PacketIds::RemoveActor;
    std::string unrelated = "block";
    EXPECT_EQ(
        protocol::remapLocalPlayerPacket(protocol::PacketIds::UpdateBlock, unrelated, {}, {}).status,
        protocol::LocalPlayerRemapStatus::NotApplicable
    );
    EXPECT_EQ(queue.processIncoming(protocol::PacketIds::UpdateBlock, unrelated, {}, {}), Decision::PassThrough);
    EXPECT_EQ(unrelated, "block");
    auto remote = protocol::encodeRemoveActor(99);
    EXPECT_EQ(queue.processIncoming(id, remote, {}, spec), Decision::PassThrough);
    EXPECT_EQ(remote, protocol::encodeRemoveActor(99));
    std::string malformed;
    EXPECT_EQ(queue.processIncoming(id, malformed, {}, spec), Decision::Drop);
    EXPECT_EQ(queue.stats().droppedFailedCount, 1u);
    auto cerealLocal = protocol::encodeRemoveActor(42);
    EXPECT_EQ(queue.processIncoming(id, cerealLocal, 5u, spec), Decision::Remapped);
    EXPECT_EQ(cerealLocal, protocol::encodeRemoveActor(7));
    auto local = protocol::encodeRemoveActor(42);
    EXPECT_EQ(queue.processIncoming(id, local, 6u, spec), Decision::Drop);
    EXPECT_EQ(queue.stats().droppedFailedCount, 2u);
    EXPECT_EQ(queue.pendingCount(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, NativeAdapterHandlesImmediateAndDeferredPlayerList) {
    game::fake::ScopedFakeContext ctx;
    auto const native = game::fake::nativeRemap(ctx);
    DeferredSensitivePacketQueue queue;
    using Decision = SensitivePacketDecision;
    auto const id = protocol::PacketIds::PlayerList;
    std::array<uint8_t, 16> const source{0x11}, target{0xaa};
    protocol::LocalPlayerRemapSpec spec{
        .sourceUniqueId = 42, .sourceUuid = source, .targetUniqueId = -999, .targetUuid = target
    };
    auto const original = buildPlayerListAddPayload(source, 42, "Local");
    auto const expected = buildPlayerListAddPayload(target, -999, "Local");
    auto payload = original;
    EXPECT_EQ(queue.processIncoming(id, payload, {}, spec), Decision::Drop);
    EXPECT_EQ(queue.stats().droppedFailedCount, 1u);
    EXPECT_EQ(payload, original);
    EXPECT_EQ(queue.processIncoming(id, payload, {}, spec, {}, native), Decision::Remapped);
    EXPECT_EQ(payload, expected);
    payload = original;
    ASSERT_EQ(queue.processIncoming(id, payload, 0u, {}, {}, native), Decision::Deferred);
    std::vector<format::SerializedPacket> ready;
    queue.drainResolved(spec, ready, native);
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready.front().packetId, id);
    EXPECT_EQ(ready.front().payload, expected);
    EXPECT_EQ(queue.stats().flushedRemappedCount, 1u);
    EXPECT_EQ(queue.pendingBytes(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, PacketLimitEvictsOldestAndDrainsResolvedInOrder) {
    DeferredSensitivePacketQueue queue(2);
    auto const                   id = protocol::PacketIds::RemoveActor;
    for (auto actor : {11, 42, 99}) {
        auto payload = protocol::encodeRemoveActor(actor);
        ASSERT_EQ(queue.processIncoming(id, payload, {}, {}), SensitivePacketDecision::Deferred);
    }
    EXPECT_EQ(queue.stats().deferredCount, 3u);
    EXPECT_EQ(queue.stats().droppedOverflowCount, 1u);
    std::vector<format::SerializedPacket> ready;
    queue.drainResolved({}, ready);
    EXPECT_TRUE(ready.empty());
    EXPECT_EQ(queue.pendingCount(), 2u);
    protocol::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId = 42;
    spec.targetUniqueId = 7;
    queue.drainResolved(spec, ready);
    ASSERT_EQ(ready.size(), 2u);
    EXPECT_EQ(ready[0].payload, protocol::encodeRemoveActor(7));
    EXPECT_EQ(ready[1].payload, protocol::encodeRemoveActor(99));
    EXPECT_EQ(queue.stats().flushedRemappedCount, 1u);
    EXPECT_EQ(queue.stats().flushedRemoteCount, 1u);
    EXPECT_EQ(queue.pendingCount(), 0u);
    EXPECT_EQ(queue.pendingBytes(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, ByteLimitEvictsOldestAndRejectsOversizedPackets) {
    DeferredSensitivePacketQueue queue(8, 4);
    auto const                   enqueue = [&](std::string payload) {
        return queue.processIncoming(protocol::PacketIds::RemoveActor, payload, {}, {});
    };
    EXPECT_EQ(enqueue(protocol::encodeRemoveActor(100)), SensitivePacketDecision::Deferred);
    EXPECT_EQ(enqueue(protocol::encodeRemoveActor(200)), SensitivePacketDecision::Deferred);
    EXPECT_EQ(queue.pendingBytes(), 4u);
    EXPECT_EQ(enqueue(protocol::encodeRemoveActor(10000)), SensitivePacketDecision::Deferred);
    EXPECT_EQ(queue.stats().droppedOverflowCount, 2u);
    EXPECT_EQ(enqueue(protocol::encodeRemoveActor(1LL << 28)), SensitivePacketDecision::Drop);
    EXPECT_EQ(queue.stats().droppedOverflowCount, 3u);
    EXPECT_EQ(queue.pendingBytes(), 3u);
    EXPECT_EQ(queue.dropAllUnresolved(), 1u);
    EXPECT_EQ(queue.stats().droppedUnresolvedCount, 1u);
    EXPECT_EQ(queue.pendingCount(), 0u);
    EXPECT_EQ(queue.pendingBytes(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, HoldsResolvedPacketsUntilDimensionPromotionOrDiscard) {
    DeferredSensitivePacketQueue queue;
    for (int dim : {1, 2, 3}) {
        auto payload = protocol::encodeRemoveActor(dim);
        ASSERT_EQ(
            queue.processIncoming(protocol::PacketIds::RemoveActor, payload, {}, {}, dim),
            SensitivePacketDecision::Deferred
        );
    }
    protocol::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId = 1;
    spec.targetUniqueId = 7;
    std::vector<format::SerializedPacket> ready;
    queue.drainResolved(spec, ready);
    EXPECT_TRUE(ready.empty());
    EXPECT_EQ(queue.pendingCount(), 3u);
    EXPECT_EQ(queue.discardStagedDimension(2), 1u);
    queue.promoteStagedDimension(1);
    EXPECT_EQ(queue.stats().droppedUnresolvedCount, 2u);
    queue.drainResolved(spec, ready);
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready.front().payload, protocol::encodeRemoveActor(7));
    EXPECT_EQ(queue.pendingBytes(), 0u);
}

TEST(RecordingSnapshotReadinessTest, SessionStateDistinguishesTransitionAndMissingPrerequisites) {
    using Session = game::SessionState;
    using Status  = RecordingSnapshotStatus;
    Session ready;
    ready.inWorld = ready.playerAvailable = ready.clientAvailable = ready.readyToRender = true;
    for (bool pending : {false, true}) {
        auto const result = evaluateSnapshotReadiness(ready, pending);
        EXPECT_EQ(result.status, Status::Ready);
        EXPECT_TRUE(result.reason.empty());
        auto outside                 = ready;
        outside.inWorld              = false;
        outside.loadingScreenVisible = true;
        EXPECT_EQ(evaluateSnapshotReadiness(outside, pending).status, Status::NotReady);
        for (auto flag : {&Session::loadingScreenVisible, &Session::waitingForDimensionAck}) {
            auto transitioning            = ready;
            transitioning.*flag           = true;
            transitioning.playerAvailable = false;
            EXPECT_EQ(evaluateSnapshotReadiness(transitioning, pending).status, Status::Pending);
        }
        auto const waiting = pending ? Status::Pending : Status::NotReady;
        for (auto flag : {&Session::playerAvailable, &Session::clientAvailable, &Session::readyToRender}) {
            auto missing  = ready;
            missing.*flag = false;
            EXPECT_EQ(evaluateSnapshotReadiness(missing, pending).status, waiting);
        }
        auto invalid        = ready;
        invalid.guard.dimensionId = -1;
        EXPECT_EQ(evaluateSnapshotReadiness(invalid, pending).status, waiting);
    }
}

TEST(RecordingSnapshotReadinessTest, SessionStateHonorsHeightRangeAndDegradationFlags) {
    game::DimensionProfile session;
    session.dimensionId        = 42;
    session.name      = "Extended";
    session.bounds.minY = -16;
    session.bounds.maxY = 512;
    auto const fallback        = resolveRecordingDimensionInfo(session.dimensionId);
    EXPECT_TRUE(fallback.valid);
    EXPECT_TRUE(fallback.degradedDimensionRange);
    EXPECT_EQ(fallback.name, "unknown:42");
    EXPECT_EQ(fallback.minHeight, -64);
    EXPECT_EQ(fallback.maxHeight, 320);
    for (bool degraded : {false, true}) {
        session.bounds.degraded = degraded;
        auto const info                = resolveRecordingDimensionInfo(session.dimensionId, &session);
        EXPECT_TRUE(info.valid);
        EXPECT_EQ(info.dimensionId, session.dimensionId);
        EXPECT_EQ(info.degradedDimensionRange, degraded);
        EXPECT_EQ(info.name, session.name);
        EXPECT_EQ(info.minHeight, -16);
        EXPECT_EQ(info.maxHeight, 512);
    }
    session.bounds.degraded = false;
    session.bounds.maxY     = session.bounds.minY;
    EXPECT_TRUE(resolveRecordingDimensionInfo(42, &session).degradedDimensionRange);
    session.name.clear();
    auto const nether = resolveRecordingDimensionInfo(1, &session);
    EXPECT_EQ(nether.name, "Nether");
    EXPECT_EQ(nether.minHeight, 0);
    EXPECT_EQ(nether.maxHeight, 128);
    EXPECT_FALSE(resolveRecordingDimensionInfo(-1, &session).valid);
}

TEST(RecordingSnapshotReadinessTest, DistinguishesInitialAndPendingDimensionSnapshots) {
    using Status   = RecordingSnapshotStatus;
    using Snapshot = game::SessionState;
    Snapshot ready{};
    ready.guard.dimensionId = 0;
    ready.playerAvailable = ready.clientAvailable = ready.readyToRender = true;
    ready.loadingScreenVisible = ready.waitingForDimensionAck = false;
    for (bool pending : {false, true}) {
        ready.inWorld = false;
        EXPECT_EQ(evaluateSnapshotReadiness(ready, pending).status, Status::NotReady);
        ready.inWorld = true;
        EXPECT_EQ(evaluateSnapshotReadiness(ready, pending).status, Status::Ready);
        for (auto flag : {&Snapshot::loadingScreenVisible, &Snapshot::waitingForDimensionAck}) {
            auto snapshot  = ready;
            snapshot.*flag = true;
            EXPECT_EQ(evaluateSnapshotReadiness(snapshot, pending).status, Status::Pending);
        }
        auto const waiting = pending ? Status::Pending : Status::NotReady;
        for (auto flag : {&Snapshot::playerAvailable, &Snapshot::clientAvailable, &Snapshot::readyToRender}) {
            auto snapshot  = ready;
            snapshot.*flag = false;
            EXPECT_EQ(evaluateSnapshotReadiness(snapshot, pending).status, waiting);
        }
        auto unknown             = ready;
        unknown.guard.dimensionId = -1;
        EXPECT_EQ(evaluateSnapshotReadiness(unknown, pending).status, waiting);
    }
}

TEST(RecordingSnapshotReadinessTest, ResolvesDefaultRuntimeAndDegradedDimensionBounds) {
    auto const check = [](int id, int low, int high, std::string_view name) {
        auto const info = resolveRecordingDimensionInfo(id);
        EXPECT_TRUE(info.valid);
        EXPECT_FALSE(info.degradedDimensionRange);
        EXPECT_EQ(info.dimensionId, id);
        EXPECT_EQ(info.minHeight, low);
        EXPECT_EQ(info.maxHeight, high);
        EXPECT_EQ(info.name, name);
    };
    check(0, -64, 320, "Overworld");
    check(1, 0, 128, "Nether");
    check(2, 0, 256, "TheEnd");
    game::DimensionProfile runtime{};
    runtime.bounds.minY = -16;
    runtime.bounds.maxY = 512;
    runtime.name      = "Extended";
    for (int id : {1, 42}) {
        runtime.dimensionId = id;
        auto const info          = resolveRecordingDimensionInfo(id, &runtime);
        EXPECT_TRUE(info.valid);
        EXPECT_FALSE(info.degradedDimensionRange);
        EXPECT_EQ(info.minHeight, -16);
        EXPECT_EQ(info.maxHeight, 512);
        EXPECT_EQ(info.name, "Extended");
    }
    runtime.bounds.maxY = -16;
    auto const fallback        = resolveRecordingDimensionInfo(42, &runtime);
    EXPECT_TRUE(fallback.valid);
    EXPECT_TRUE(fallback.degradedDimensionRange);
    EXPECT_EQ(fallback.minHeight, -64);
    EXPECT_EQ(fallback.maxHeight, 320);
    EXPECT_EQ(fallback.name, "unknown:42");
    EXPECT_TRUE(resolveRecordingDimensionInfo(42).degradedDimensionRange);
    EXPECT_FALSE(resolveRecordingDimensionInfo(-1).valid);
}

TEST(DimensionTransitionStagingTest, SupersedingTargetCommitsOnlyLatestPackets) {
    DimensionTransitionStaging staging;
    EXPECT_FALSE(staging.stagePacket({1, "idle"}));
    ASSERT_TRUE(staging.beginOrSupersede(1));
    ASSERT_TRUE(staging.stagePacket({1, "B"}));
    EXPECT_FALSE(staging.advanceTickAndCheckTimeout());
    EXPECT_FALSE(staging.beginOrSupersede(1));
    EXPECT_EQ(staging.stagedPacketCount(), 1u);
    ASSERT_TRUE(staging.beginOrSupersede(2));
    EXPECT_EQ(staging.targetDimensionId(), 2);
    EXPECT_EQ(staging.elapsedTicks(), 0);
    EXPECT_EQ(staging.stagedPacketCount(), 0u);
    EXPECT_EQ(staging.stats().supersededTransitions, 1u);
    ASSERT_TRUE(staging.stagePacket({2, "C"}));
    auto const packets = staging.commit(2);
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_EQ(packets.front().payload, "C");
    EXPECT_EQ(staging.stats().committedTransitions, 1u);
    EXPECT_FALSE(staging.active());
}

TEST(DimensionTransitionStagingTest, ReturnToOriginAndMismatchedCommitDiscardPackets) {
    DimensionTransitionStaging staging;
    ASSERT_TRUE(staging.beginOrSupersede(1));
    ASSERT_TRUE(staging.stagePacket({1, "B"}));
    staging.cancelReturnToOrigin();
    EXPECT_FALSE(staging.active());
    EXPECT_EQ(staging.stagedPacketCount(), 0u);
    EXPECT_TRUE(staging.commit(0).empty());
    ASSERT_TRUE(staging.beginOrSupersede(1));
    ASSERT_TRUE(staging.stagePacket({1, "B"}));
    EXPECT_TRUE(staging.commit(2).empty());
    EXPECT_FALSE(staging.active());
    EXPECT_EQ(staging.stats().supersededTransitions, 2u);
    EXPECT_EQ(staging.stats().committedTransitions, 0u);
}

TEST(DimensionTransitionStagingTest, TimeoutAndCloseDiscardActiveBucketOnce) {
    DimensionTransitionStaging staging;
    staging.setTimeoutTicks(3);
    ASSERT_TRUE(staging.beginOrSupersede(1));
    ASSERT_TRUE(staging.stagePacket({1, "timeout"}));
    EXPECT_FALSE(staging.advanceTickAndCheckTimeout(2));
    EXPECT_TRUE(staging.advanceTickAndCheckTimeout());
    EXPECT_FALSE(staging.advanceTickAndCheckTimeout(3));
    EXPECT_EQ(staging.stats().discardedOnTimeout, 1u);
    EXPECT_EQ(staging.stagedPacketCount(), 0u);
    ASSERT_TRUE(staging.beginOrSupersede(2));
    ASSERT_TRUE(staging.stagePacket({2, "close"}));
    staging.discardOnClose();
    staging.discardOnClose();
    EXPECT_EQ(staging.stats().discardedOnClose, 1u);
    EXPECT_FALSE(staging.active());
    EXPECT_EQ(staging.stagedPacketCount(), 0u);
}

TEST(DimensionTransitionStagingTest, CountsPacketAndByteOverflowWithoutEvictingAcceptedPackets) {
    DimensionTransitionStaging staging;
    ASSERT_TRUE(staging.beginOrSupersede(1));
    for (std::size_t i = 0; i < DimensionTransitionStaging::kDefaultMaxPackets; ++i) {
        ASSERT_TRUE(staging.stagePacket({1, "x"}));
    }
    EXPECT_FALSE(staging.stagePacket({1, "overflow"}));
    EXPECT_EQ(staging.stats().droppedOverflowPackets, 1u);
    EXPECT_EQ(staging.stagedPacketCount(), DimensionTransitionStaging::kDefaultMaxPackets);
    ASSERT_TRUE(staging.beginOrSupersede(2));
    ASSERT_TRUE(staging.stagePacket({2, std::string(DimensionTransitionStaging::kDefaultMaxBytes, 'x')}));
    EXPECT_FALSE(staging.stagePacket({2, "y"}));
    EXPECT_EQ(staging.stats().droppedOverflowPackets, 2u);
    EXPECT_EQ(staging.stagedPacketCount(), 1u);
}

TEST(ClientTickDeduplicatorTest, AcceptsOnlyClientTicksOnceUntilReset) {
    ClientTickDeduplicator ticks;
    int                    client{}, server{};
    EXPECT_FALSE(ticks.shouldAccept(nullptr, nullptr, &server, true, 10));
    EXPECT_FALSE(ticks.shouldAccept(&server, &client, &server, true, 10));
    EXPECT_FALSE(ticks.shouldAccept(&server, nullptr, &server, true, 10));
    EXPECT_FALSE(ticks.shouldAccept(&client, nullptr, &server, false, 10));
    EXPECT_TRUE(ticks.shouldAccept(&client, &client, &server, true, 10));
    EXPECT_FALSE(ticks.shouldAccept(&client, &client, &server, true, 10));
    EXPECT_TRUE(ticks.shouldAccept(&client, nullptr, &server, true, 11));
    EXPECT_FALSE(ticks.shouldAccept(&client, &client, &server, true, 11));
    ticks.reset();
    EXPECT_TRUE(ticks.shouldAccept(&client, &client, &server, true, 11));
}


[[nodiscard]] std::string fullChunkAt(int32_t dimension, std::string_view state, bool cached = false, int32_t x = 2) {
    format::ByteBuffer buf;
    buf.writeVarInt(x);
    buf.writeVarInt(3);
    buf.writeVarInt(dimension);
    buf.writeUnsignedVarInt(1);
    buf.writeBool(false); // No optional subchunk limit.
    buf.writeBool(cached);
    buf.writeUnsignedVarInt(cached ? 1 : 0); // The hash vector is present even without caching.
    if (cached) {
        buf.writeUnsignedInt(42);
        buf.writeUnsignedInt(0);
    }
    buf.writeString(state);
    return std::string(buf.view());
}

[[nodiscard]] std::string
subChunkAt(int32_t dimension, std::string_view state, bool includeFailure = false, int32_t x = 2) {
    std::vector<protocol::SubChunkEntryData> entries;
    if (!state.empty()) {
        auto& entry              = entries.emplace_back();
        entry.coord              = {dimension, x, 4, 3};
        entry.result             = protocol::kSubChunkResultSuccess;
        entry.serializedSubChunk = std::string(state);
    }
    if (includeFailure) {
        auto& entry  = entries.emplace_back();
        entry.coord  = {dimension, x, 5, 3};
        entry.result = 2;
    }
    return protocol::encodeSubChunkPacket(dimension, x, 4, 3, entries);
}

struct TerrainDrainFixture {
    TerrainReconstruction terrain;
    std::vector<int32_t>  visits;
    int32_t               readyFrom{};
    TerrainReconstructCallbacks callbacks{
        [this](int32_t, int32_t x, int32_t) {
            visits.push_back(x);
            return ColumnState{.loaded = x >= readyFrom};
        },
        [](int32_t dim, int32_t x, int32_t) {
            return SerializedColumn{
                {protocol::PacketIds::FullChunkData, fullChunkAt(dim, "level", false, x)},
                {{protocol::PacketIds::SubChunkPacket, subChunkAt(dim, "sub", false, x)}},
                {}
            };
        }
    };

    void enqueue(int32_t x, int32_t dim = 0) {
        auto const out =
            terrain.handleTerrainCapturePacket(protocol::PacketIds::FullChunkData, fullChunkAt(dim, "blob", true, x));
        EXPECT_EQ(out.disposition, TerrainCaptureDisposition::DeferredForReconstruction);
    }
};

TEST(TerrainReconstructionTest, ShutdownDrainsRemainingReadyColumnsInOnePass) {
    TerrainDrainFixture f;
    for (int x = 0; x < 12; ++x) f.enqueue(x);
    auto const tick = f.terrain.drainReconstructed(0, f.callbacks, false, std::chrono::seconds(10));
    ASSERT_EQ(tick.packets.size(), 16u);
    ASSERT_EQ(f.terrain.pendingCount(), 4u);

    auto const finish = f.terrain.drainReconstructed(0, f.callbacks, true, std::chrono::milliseconds(0), 1, 1);
    EXPECT_EQ(finish.packets.size(), 8u);
    EXPECT_EQ(f.terrain.pendingCount(), 0u);
    EXPECT_TRUE((f.visits == std::vector<int32_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}));
}

TEST(TerrainReconstructionTest, ReconstructionCapResumesBeforeNewLowerKeysAndWraps) {
    TerrainDrainFixture f;
    for (int x = 1; x <= 5; ++x) f.enqueue(x);
    for (auto remaining : {3u, 2u, 0u}) {
        auto const out = f.terrain.drainReconstructed(0, f.callbacks, false, std::chrono::seconds(10), 2);
        EXPECT_EQ(out.disposition, TerrainCaptureDisposition::ReconstructedImmediate);
        EXPECT_EQ(out.packets.size(), 4u);
        EXPECT_EQ(f.terrain.pendingCount(), remaining);
        if (remaining == 3u) f.enqueue(0);
    }
    EXPECT_TRUE((f.visits == std::vector<int32_t>{1, 2, 3, 4, 5, 0}));
}

TEST(TerrainReconstructionTest, ExpiredDeadlineChargesOnlyVisitedColumnsForRetries) {
    TerrainDrainFixture f;
    f.readyFrom = 2;
    f.enqueue(0);
    f.enqueue(1);
    auto const tick = [&] { return f.terrain.drainReconstructed(0, f.callbacks, false, std::chrono::milliseconds(0)); };
    for (unsigned retry = 1; retry < TerrainReconstruction::kMaxDeferRetries; ++retry) {
        for (int x : {0, 1}) {
            ASSERT_EQ(tick().disposition, TerrainCaptureDisposition::DeferredForReconstruction);
            ASSERT_EQ(f.visits.size(), 1u);
            EXPECT_EQ(f.visits.front(), x);
            f.visits.clear();
        }
    }
    f.readyFrom = 0;
    EXPECT_EQ(tick().disposition, TerrainCaptureDisposition::ReconstructedImmediate);
    EXPECT_EQ(tick().disposition, TerrainCaptureDisposition::ReconstructedImmediate);
    EXPECT_EQ(f.terrain.pendingCount(), 0u);
}

TEST(TerrainReconstructionTest, InspectionCapGivesReadyColumnsATurnBehindMissingColumns) {
    TerrainDrainFixture f;
    f.readyFrom = 2;
    for (int x : {0, 1, 2}) f.enqueue(x);
    auto const tick = [&] { return f.terrain.drainReconstructed(0, f.callbacks, false, std::chrono::seconds(10), 8, 2); };
    EXPECT_EQ(tick().disposition, TerrainCaptureDisposition::DeferredForReconstruction);
    EXPECT_EQ(tick().disposition, TerrainCaptureDisposition::ReconstructedImmediate);
    EXPECT_EQ(f.terrain.pendingCount(), 2u);
    EXPECT_EQ(tick().disposition, TerrainCaptureDisposition::DeferredForReconstruction);
    EXPECT_TRUE((f.visits == std::vector<int32_t>{0, 1, 2, 0, 1, 0}));
}

TEST(TerrainReconstructionTest, DimensionTransitionsRestartTraversalAndKeepStagedColumnsIsolated) {
    TerrainDrainFixture f;
    f.readyFrom = 10;
    f.enqueue(1);
    f.enqueue(2);
    auto const tick = [&](int dim) {
        return f.terrain.drainReconstructed(dim, f.callbacks, false, std::chrono::milliseconds(0));
    };
    EXPECT_EQ(tick(0).disposition, TerrainCaptureDisposition::DeferredForReconstruction);
    f.terrain.stageDimensionTransition(1);
    f.enqueue(3, 1);
    EXPECT_EQ(tick(1).disposition, TerrainCaptureDisposition::NotHandled);
    f.terrain.abortDimensionStaging();
    EXPECT_EQ(tick(0).disposition, TerrainCaptureDisposition::DeferredForReconstruction);
    f.terrain.stageDimensionTransition(1);
    f.enqueue(4, 1);
    f.terrain.commitDimensionTransition(1);
    f.readyFrom = 0;
    EXPECT_EQ(tick(1).disposition, TerrainCaptureDisposition::ReconstructedImmediate);
    EXPECT_TRUE((f.visits == std::vector<int32_t>{1, 1, 4}));
    EXPECT_EQ(f.terrain.pendingCount(), 0u);
}

TEST(PassiveWorldCacheTest, CoordinateDedupKeepsLatestStateAcrossRevertsAndIsolatesDimensions) {
    for (auto const id : {protocol::PacketIds::FullChunkData, protocol::PacketIds::SubChunkPacket}) {
        PassiveWorldCache cache;
        auto const        packet = id == protocol::PacketIds::FullChunkData ? fullChunkAt : subChunkAt;
        auto const        a      = packet(0, "A", false, 2);
        auto const        b      = packet(0, "B", false, 2);
        auto const        other  = packet(1, "other", false, 2);
        ASSERT_TRUE(a != b && !a.empty() && !b.empty() && !other.empty());
        cache.observePacket(id, a);
        cache.observePacket(id, b);
        auto const changed = cache.collectSnapshot(std::nullopt, 0);
        ASSERT_EQ(changed.chunkPackets.size(), 1u);
        EXPECT_EQ(changed.chunkPackets.front().payload, b);
        cache.observePacket(id, a);
        cache.observePacket(id, other);
        auto const dim0 = cache.collectSnapshot(std::nullopt, 0);
        auto const dim1 = cache.collectSnapshot(std::nullopt, 1);
        ASSERT_EQ(dim0.chunkPackets.size(), 1u);
        ASSERT_EQ(dim1.chunkPackets.size(), 1u);
        EXPECT_EQ(dim0.chunkPackets.front().payload, a);
        EXPECT_EQ(dim1.chunkPackets.front().payload, other);
    }
}

TEST(PassiveWorldCacheTest, UnparsedTerrainKeepsArrivalOrderWithAdjacentOnlyDedup) {
    PassiveWorldCache           cache;
    for (auto const* payload : {"A", "A", "B", "A"}) {
        cache.observePacket(protocol::PacketIds::FullChunkData, payload);
    }
    auto const snapshot = cache.collectSnapshot();
    ASSERT_EQ(snapshot.chunkPackets.size(), 3u);
    EXPECT_EQ(snapshot.chunkPackets[0].payload, "A");
    EXPECT_EQ(snapshot.chunkPackets[1].payload, "B");
    EXPECT_EQ(snapshot.chunkPackets[2].payload, "A");
    EXPECT_TRUE(cache.terrainStats().degradedUnparsedTerrainPackets > 0u);
}

TEST(PassiveWorldCacheTest, DropsBlobDependentAndInvalidTerrainAndFiltersPartialSubChunks) {
    PassiveWorldCache           cache;
    cache.observePacket(protocol::PacketIds::FullChunkData, fullChunkAt(0, "blob", true));
    cache.observePacket(protocol::PacketIds::SubChunkPacket, subChunkAt(0, "", true));
    EXPECT_TRUE(cache.collectSnapshot().chunkPackets.empty());
    EXPECT_EQ(cache.terrainStats().degradedBlobTerrainPackets, 1u);
    EXPECT_EQ(cache.terrainStats().degradedInvalidTerrainPackets, 1u);

    cache.observePacket(protocol::PacketIds::SubChunkPacket, subChunkAt(0, "valid", true));
    auto const snapshot = cache.collectSnapshot();
    ASSERT_EQ(snapshot.chunkPackets.size(), 1u);
    EXPECT_EQ(snapshot.chunkPackets.front().payload, subChunkAt(0, "valid"));
    EXPECT_EQ(cache.terrainStats().filteredSubChunkPackets, 1u);
    EXPECT_EQ(cache.terrainStats().droppedSubChunkEntries, 1u);
}

TEST(PassiveWorldCacheTest, PlayerListRemoveClearsLocalCandidateAndWorldSessionChangeResetsCache) {
    PassiveWorldCache             cache;
    std::array<uint8_t, 16> const uuid{0x41};
    cache.onWorldSessionChanged(1);
    cache.observePacket(protocol::PacketIds::StartGame, startGamePayload(1, 64, 2));
    cache.observePacket(protocol::PacketIds::PlayerList, buildPlayerListAddPayload(uuid, 42, "Local"));
    ASSERT_TRUE(cache.localPlayerIdentity().has_value());
    EXPECT_EQ(cache.localPlayerIdentity()->uuid, uuid);
    format::ByteBuffer remove;
    remove.writeUnsignedVarInt(1);
    remove.writeByte(0);
    remove.writeByte(1);
    remove.write(uuid.data(), uuid.size());
    cache.observePacket(protocol::PacketIds::PlayerList, std::string(remove.view()));
    EXPECT_FALSE(cache.localPlayerIdentity().has_value());
    EXPECT_FALSE(cache.buildLocalPlayerRemapSpec().sourceUuid.has_value());
    cache.observePacket(protocol::PacketIds::FullChunkData, fullChunkAt(0, "old"));
    ASSERT_TRUE(cache.startGameIdentity().has_value());
    ASSERT_EQ(cache.fullChunkCount(), 1u);
    cache.onWorldSessionChanged(2);
    EXPECT_TRUE(cache.empty());
    EXPECT_FALSE(cache.buildLocalPlayerRemapSpec().hasAnySource());
    EXPECT_TRUE(cache.collectSnapshot().chunkPackets.empty());
}

TEST(PassiveWorldCacheTest, IsolatesSubChunksByTargetDimensionAndPreservesDimensionlessPackets) {
    PassiveWorldCache cache;
    std::string const dim0Payload          = subChunkPacketPayload(false, 0);
    std::string const dim1Payload          = subChunkPacketPayload(false, 1);
    std::string const dimensionlessPayload = "synthetic_dimless_subchunk";

    cache.observePacket(core::protocol::PacketIds::SubChunkPacket, dim0Payload);
    cache.observePacket(core::protocol::PacketIds::SubChunkPacket, dim1Payload);
    cache.observePacket(core::protocol::PacketIds::SubChunkPacket, dimensionlessPayload);

    auto const snap0 = cache.collectSnapshot(std::nullopt, 0);
    EXPECT_EQ(snap0.subChunkCount, 2u);
    ASSERT_EQ(snap0.chunkPackets.size(), 2u);
    EXPECT_EQ(snap0.chunkPackets[0].payload, dim0Payload);
    EXPECT_EQ(snap0.chunkPackets[1].payload, dimensionlessPayload);

    auto const snap1 = cache.collectSnapshot(std::nullopt, 1);
    EXPECT_EQ(snap1.subChunkCount, 2u);
    ASSERT_EQ(snap1.chunkPackets.size(), 2u);
    EXPECT_EQ(snap1.chunkPackets[0].payload, dim1Payload);
    EXPECT_EQ(snap1.chunkPackets[1].payload, dimensionlessPayload);

    auto const snapAll = cache.collectSnapshot(std::nullopt, std::nullopt);
    EXPECT_EQ(snapAll.subChunkCount, 3u);
    EXPECT_EQ(snapAll.chunkPackets.size(), 3u);
}

TEST(PassiveWorldCacheTest, DefersLocalIdentityUntilStartGameMatchesObservedPlayerList) {
    constexpr std::array<uint8_t, 16> kRemoteUuid{
        0x21,
        0x22,
        0x23,
        0x24,
        0x25,
        0x26,
        0x47,
        0x28,
        0x89,
        0x2a,
        0x2b,
        0x2c,
        0x2d,
        0x2e,
        0x2f,
        0x30,
    };
    constexpr std::array<uint8_t, 16> kLocalUuid{
        0x11,
        0x12,
        0x13,
        0x14,
        0x15,
        0x16,
        0x47,
        0x18,
        0x89,
        0x1a,
        0x1b,
        0x1c,
        0x1d,
        0x1e,
        0x1f,
        0x20,
    };

    PassiveWorldCache cache;
    cache.observePacket(core::protocol::PacketIds::PlayerList, buildPlayerListAddPayload(kRemoteUuid, 100, "Remote"));
    cache.observePacket(core::protocol::PacketIds::PlayerList, buildPlayerListAddPayload(kLocalUuid, 42, "Local"));

    EXPECT_FALSE(cache.startGameIdentity().has_value());
    EXPECT_FALSE(cache.localPlayerIdentity().has_value());
    auto const preStartSpec = cache.buildLocalPlayerRemapSpec();
    EXPECT_FALSE(preStartSpec.sourceUniqueId.has_value());
    EXPECT_FALSE(preStartSpec.sourceRuntimeId.has_value());
    EXPECT_FALSE(preStartSpec.sourceUuid.has_value());

    // StartGame carries uniqueId=42 and runtimeId=7, matching the cached PlayerList entry.
    cache.observePacket(core::protocol::PacketIds::StartGame, startGamePayload(0.0f, 64.0f, 0.0f));
    ASSERT_TRUE(cache.startGameIdentity().has_value());
    ASSERT_TRUE(cache.localPlayerIdentity().has_value());
    EXPECT_EQ(cache.localPlayerIdentity()->uniqueId, 42);
    EXPECT_EQ(cache.localPlayerIdentity()->uuid, kLocalUuid);

    auto const postStartSpec = cache.buildLocalPlayerRemapSpec();
    EXPECT_EQ(postStartSpec.sourceUniqueId, std::optional<int64_t>{42});
    EXPECT_EQ(postStartSpec.sourceRuntimeId, std::optional<uint64_t>{7ULL});
    std::optional<std::array<uint8_t, 16>> const kExpectedUuid{kLocalUuid};
    EXPECT_EQ(postStartSpec.sourceUuid, kExpectedUuid);
}

TEST(EntityDeltaTrackerTest, ObservesOnlyPortableEmptyEquipmentLayouts) {
    namespace ids = core::protocol::PacketIds;
    using Slot    = format::PersistentItemSlotKind;

    EntityDeltaTracker             tracker;
    protocol::LocalPlayerRemapSpec spec;

    format::ByteBuffer addActor;
    addActor.writeVarInt64(10);
    addActor.writeUnsignedVarInt64(20);
    tracker.observePacket(ids::AddActor, addActor.view(), 0, spec);

    auto const sendEquip = [&](uint16_t id, std::string_view tail) {
        format::ByteBuffer buf;
        buf.writeUnsignedVarInt64(20);
        buf.write(tail.data(), tail.size());
        tracker.observePacket(id, buf.view(), 0, spec);
    };
    auto const emptyEntry = [](Slot slot) {
        return format::PersistentItemUpdateEntry{10, 20, slot, false, {}};
    };
    auto const expectItems = [&](std::vector<format::PersistentItemUpdateEntry> const& expected) {
        auto const actual = tracker.drainPersistentUpdates().persistentItemUpdates;
        ASSERT_EQ(actual.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            EXPECT_EQ(actual[i].actorUniqueId, expected[i].actorUniqueId);
            EXPECT_EQ(actual[i].actorRuntimeId, expected[i].actorRuntimeId);
            EXPECT_EQ(static_cast<unsigned>(actual[i].slot), static_cast<unsigned>(expected[i].slot));
            EXPECT_EQ(actual[i].wasNonEmpty, expected[i].wasNonEmpty);
            EXPECT_EQ(actual[i].itemNbt, expected[i].itemNbt);
        }
    };

    // ManualOnly empty PlayerEquipment (4B) for container 0 (MainHand) and 119 (Offhand).
    sendEquip(ids::PlayerEquipment, std::string(4, '\0'));
    sendEquip(ids::PlayerEquipment, std::string("\x00\x00\x00\x77", 4));
    // ManualOnly empty MobArmorEquipment (5B).
    sendEquip(ids::MobArmorEquipment, std::string(5, '\0'));
    // CerealOnly empty PlayerEquipment (11B: 8 zero bytes + 3 trailing bytes).
    sendEquip(ids::PlayerEquipment, std::string(8, '\0') + std::string("\x01\x02\x00", 3));
    sendEquip(ids::PlayerEquipment, std::string(8, '\0') + std::string("\x01\x02\x77", 3));
    // CerealOnly empty MobArmorEquipment (40B all zero).
    sendEquip(ids::MobArmorEquipment, std::string(40, '\0'));

    expectItems({
        emptyEntry(Slot::MainHand),
        emptyEntry(Slot::Offhand),
        emptyEntry(Slot::ArmorHead),
        emptyEntry(Slot::ArmorChest),
        emptyEntry(Slot::ArmorLegs),
        emptyEntry(Slot::ArmorFeet),
        emptyEntry(Slot::ArmorBody),
        emptyEntry(Slot::MainHand),
        emptyEntry(Slot::Offhand),
        emptyEntry(Slot::ArmorHead),
        emptyEntry(Slot::ArmorChest),
        emptyEntry(Slot::ArmorLegs),
        emptyEntry(Slot::ArmorFeet),
        emptyEntry(Slot::ArmorBody),
    });

    // Non-empty, wrong container, and wrong length payloads must not emit clears.
    sendEquip(ids::PlayerEquipment, std::string("\x01\x00\x00\x00", 4));
    sendEquip(ids::PlayerEquipment, std::string(7, '\0') + std::string("\x01\x00\x00\x00", 4));
    sendEquip(ids::PlayerEquipment, std::string("\x00\x00\x00\x01", 4));
    sendEquip(ids::PlayerEquipment, std::string(10, '\0') + std::string("\x01", 1));
    sendEquip(ids::PlayerEquipment, std::string(3, '\0'));
    sendEquip(ids::PlayerEquipment, std::string(5, '\0'));
    sendEquip(ids::PlayerEquipment, std::string(10, '\0'));
    sendEquip(ids::PlayerEquipment, std::string(12, '\0'));
    sendEquip(ids::MobArmorEquipment, std::string(4, '\0') + std::string("\x01", 1));
    sendEquip(ids::MobArmorEquipment, std::string(39, '\0') + std::string("\x01", 1));
    sendEquip(ids::MobArmorEquipment, std::string(4, '\0'));
    sendEquip(ids::MobArmorEquipment, std::string(6, '\0'));
    sendEquip(ids::MobArmorEquipment, std::string(39, '\0'));
    sendEquip(ids::MobArmorEquipment, std::string(41, '\0'));

    expectItems({});
}

} // namespace
} // namespace playback::core::recording

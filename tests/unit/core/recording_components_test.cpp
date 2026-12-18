#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/ClientTickDeduplicator.h"
#include "playback/core/recording/DeferredSensitivePacketQueue.h"
#include "playback/core/recording/DimensionTransitionStaging.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/GameRuntimeRecordingBackend.h"
#include "playback/core/recording/LocalViewTracker.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/ModDataRecorder.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingNaming.h"
#include "playback/core/recording/RecordingSnapshotReadiness.h"
#include "playback/game/Client.h"
#include "playback/packet/CustomPacketFilter.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/NativeRecordingPorts.h"
#include "playback/ports/PacketCodec.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "testing/fake_packet_codec.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

namespace playback::core::recording {
namespace {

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

// Unresolved Bedrock spawn: 32768 + the player eye height written into StartGame before the real position arrives.
constexpr float kUnresolvedSpawnY = 32769.621f;
constexpr float kDefaultSeedY     = 72.0f;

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

void observeStartGame(GameRuntimeRecordingBackend& backend, float x, float y, float z) {
    backend.onIdleObservedPacket(core::protocol::PacketIds::StartGame, startGamePayload(x, y, z));
}

void seedRememberedPose(testing::fakes::FakeGameRuntime& runtime, GameRuntimeRecordingBackend& backend, float y) {
    runtime.livePose = ports::LivePose{1.0f, y, 2.0f, 10.0f, -5.0f, 80.0f, true};
    ports::RecordingTickDelta delta;
    backend.collectTickStateDelta(delta, nullptr);
    runtime.livePose.valid = false;
}

struct SeededSnapshot {
    ports::RecordingSnapshotBundle bundle;
    bool                           hasView{false};
};

[[nodiscard]] SeededSnapshot seedAndRead(GameRuntimeRecordingBackend& backend) {
    backend.onRecordingStarted({}, {});
    ports::RecordingSnapshotBundle bundle;
    auto const                     status = backend.stepInitialSnapshot(bundle, false, false, nullptr);
    EXPECT_EQ(status, ports::RecordingSnapshotStatus::Ready);
    return SeededSnapshot{std::move(bundle), bundle.context.hasView};
}

void expectDefaultSeed(SeededSnapshot const& seeded) {
    EXPECT_FALSE(seeded.hasView);
    EXPECT_NEAR(seeded.bundle.context.y, kDefaultSeedY, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.x, 0.0f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.z, 0.0f, 1e-3f);
    auto const parsed = ports::packetCodec().parseAddPlayerHeader(seeded.bundle.localPlayerPayload.value_or(""));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_NEAR(parsed->y, kDefaultSeedY - core::camera::kPlayerEyeHeight, 1e-3f);
    EXPECT_LT(std::fabs(parsed->y), 1000.0f);
}

TEST(GameRuntimeRecordingBackendTest, RejectsUnresolvedStartGameSpawnPose) {
    testing::fakes::FakePlatformHost             host;
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);
    testing::fakes::FakeGameRuntime              runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);
    observeStartGame(backend, 12.0f, kUnresolvedSpawnY, -4.0f);

    expectDefaultSeed(seedAndRead(backend));
    EXPECT_FALSE(host.logs.empty());
}

TEST(GameRuntimeRecordingBackendTest, AcceptsStartGamePoseInsideDimensionHeight) {
    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);
    observeStartGame(backend, 8.0f, 64.62f, -3.0f);

    auto const seeded = seedAndRead(backend);
    EXPECT_FALSE(seeded.hasView);
    EXPECT_NEAR(seeded.bundle.context.x, 8.0f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.y, 64.62f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.z, -3.0f, 1e-3f);
    auto const parsed = ports::packetCodec().parseAddPlayerHeader(seeded.bundle.localPlayerPayload.value_or(""));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_NEAR(parsed->y, 64.62f - core::camera::kPlayerEyeHeight, 1e-3f);
}

TEST(GameRuntimeRecordingBackendTest, ValidLivePoseWinsOverStartGame) {
    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld  = true;
    runtime.livePose = ports::LivePose{3.0f, 80.0f, 4.0f, 15.0f, -8.0f, 70.0f, true};
    GameRuntimeRecordingBackend backend(runtime);
    observeStartGame(backend, 8.0f, 64.62f, -3.0f);

    auto const seeded = seedAndRead(backend);
    EXPECT_TRUE(seeded.hasView);
    EXPECT_NEAR(seeded.bundle.context.x, 3.0f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.y, 80.0f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.z, 4.0f, 1e-3f);
    auto const parsed = ports::packetCodec().parseAddPlayerHeader(seeded.bundle.localPlayerPayload.value_or(""));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_NEAR(parsed->y, 80.0f - core::camera::kPlayerEyeHeight, 1e-3f);
}

TEST(GameRuntimeRecordingBackendTest, SkipsOutOfRangeRememberedPose) {
    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);
    seedRememberedPose(runtime, backend, kUnresolvedSpawnY);
    observeStartGame(backend, 8.0f, 64.62f, -3.0f);

    auto const seeded = seedAndRead(backend);
    // The remembered pose is outside the range, so the in-range StartGame pose is the seed.
    EXPECT_FALSE(seeded.hasView);
    EXPECT_NEAR(seeded.bundle.context.x, 8.0f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.y, 64.62f, 1e-3f);
    EXPECT_NEAR(seeded.bundle.context.z, -3.0f, 1e-3f);
}

TEST(GameRuntimeRecordingBackendTest, SkipsNonFiniteRememberedPose) {
    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);
    seedRememberedPose(runtime, backend, std::numeric_limits<float>::quiet_NaN());

    expectDefaultSeed(seedAndRead(backend));
}

[[nodiscard]] std::string changeDimensionPayload(int32_t dimensionId) {
    core::format::ByteBuffer buf;
    buf.writeVarInt(dimensionId);
    return std::string(buf.view());
}

[[nodiscard]] std::string subChunkPacketPayload(bool cacheEnabled, int32_t dimensionId) {
    core::format::ByteBuffer buf;
    buf.writeBool(cacheEnabled);
    buf.writeVarInt(dimensionId);
    return std::string(buf.view());
}

TEST(GameRuntimeRecordingBackendTest, CurrentDimensionReadsLiveRuntimeAndFallsBackToTracked) {
    testing::fakes::FakeGameRuntime runtime;
    GameRuntimeRecordingBackend     backend(runtime);

    runtime.dimensionSnapshot.localDimensionId = 0;
    auto dim                                   = backend.currentDimension();
    EXPECT_TRUE(dim.valid);
    EXPECT_EQ(dim.dimensionId, 0);
    EXPECT_EQ(dim.minHeight, -64);
    EXPECT_EQ(dim.maxHeight, 320);
    EXPECT_EQ(dim.name, "Overworld");

    runtime.dimensionSnapshot.localDimensionId = 1;
    dim                                        = backend.currentDimension();
    EXPECT_TRUE(dim.valid);
    EXPECT_EQ(dim.dimensionId, 1);
    EXPECT_EQ(dim.minHeight, 0);
    EXPECT_EQ(dim.maxHeight, 128);
    EXPECT_EQ(dim.name, "Nether");

    runtime.dimensionSnapshot.localDimensionId = 2;
    dim                                        = backend.currentDimension();
    EXPECT_TRUE(dim.valid);
    EXPECT_EQ(dim.dimensionId, 2);
    EXPECT_EQ(dim.minHeight, 0);
    EXPECT_EQ(dim.maxHeight, 256);
    EXPECT_EQ(dim.name, "TheEnd");

    // Track Nether via idle ChangeDimension packet, then invalidate live reads.
    backend.onIdleObservedPacket(core::protocol::PacketIds::ChangeDimension, changeDimensionPayload(1));
    runtime.dimensionSnapshot.localDimensionId = -1;
    dim                                        = backend.currentDimension();
    EXPECT_EQ(dim.dimensionId, 1);
    EXPECT_EQ(dim.minHeight, 0);
    EXPECT_EQ(dim.maxHeight, 128);
    EXPECT_EQ(dim.name, "Nether");

    backend.clearPassiveCache();
    dim = backend.currentDimension();
    EXPECT_EQ(dim.dimensionId, 0);
    EXPECT_EQ(dim.minHeight, -64);
    EXPECT_EQ(dim.maxHeight, 320);
    EXPECT_EQ(dim.name, "Overworld");
}

TEST(GameRuntimeRecordingBackendTest, NonOverworldSnapshotBoundsAndRejectsOutOfRangePose) {
    testing::fakes::FakePlatformHost             host;
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);

    // Nether rejects StartGame pose above 128.
    {
        testing::fakes::FakeGameRuntime runtime;
        runtime.inWorld                            = true;
        runtime.dimensionSnapshot.localDimensionId = 1;
        GameRuntimeRecordingBackend backend(runtime);
        observeStartGame(backend, 10.0f, 200.0f, -5.0f);

        auto const seeded = seedAndRead(backend);
        expectDefaultSeed(seeded);
        EXPECT_EQ(seeded.bundle.dimensionId, 1);
        EXPECT_EQ(seeded.bundle.context.dimensionId, 1);
        EXPECT_EQ(seeded.bundle.context.dimensionMinHeight, 0);
        EXPECT_EQ(seeded.bundle.context.dimensionMaxHeight, 128);
        EXPECT_EQ(seeded.bundle.context.dimensionName, "Nether");
    }

    // Nether rejects StartGame pose below 0.
    {
        testing::fakes::FakeGameRuntime runtime;
        runtime.inWorld                            = true;
        runtime.dimensionSnapshot.localDimensionId = 1;
        GameRuntimeRecordingBackend backend(runtime);
        observeStartGame(backend, 10.0f, -10.0f, -5.0f);

        auto const seeded = seedAndRead(backend);
        expectDefaultSeed(seeded);
        EXPECT_EQ(seeded.bundle.context.dimensionId, 1);
        EXPECT_EQ(seeded.bundle.context.dimensionMinHeight, 0);
        EXPECT_EQ(seeded.bundle.context.dimensionMaxHeight, 128);
        EXPECT_EQ(seeded.bundle.context.dimensionName, "Nether");
    }

    // Nether rejects out-of-range remembered pose and falls back to in-range StartGame pose.
    {
        testing::fakes::FakeGameRuntime runtime;
        runtime.inWorld                            = true;
        runtime.dimensionSnapshot.localDimensionId = 1;
        GameRuntimeRecordingBackend backend(runtime);
        seedRememberedPose(runtime, backend, 200.0f);
        observeStartGame(backend, 6.0f, 64.0f, -2.0f);

        auto const seeded = seedAndRead(backend);
        EXPECT_FALSE(seeded.hasView);
        EXPECT_NEAR(seeded.bundle.context.x, 6.0f, 1e-3f);
        EXPECT_NEAR(seeded.bundle.context.y, 64.0f, 1e-3f);
        EXPECT_NEAR(seeded.bundle.context.z, -2.0f, 1e-3f);
        EXPECT_EQ(seeded.bundle.context.dimensionId, 1);
        EXPECT_EQ(seeded.bundle.context.dimensionMinHeight, 0);
        EXPECT_EQ(seeded.bundle.context.dimensionMaxHeight, 128);
        EXPECT_EQ(seeded.bundle.context.dimensionName, "Nether");
    }

    // TheEnd uses 0..256 bounds and name "TheEnd".
    {
        testing::fakes::FakeGameRuntime runtime;
        runtime.inWorld                            = true;
        runtime.dimensionSnapshot.localDimensionId = 2;
        GameRuntimeRecordingBackend backend(runtime);
        observeStartGame(backend, 4.0f, 180.0f, 9.0f);

        auto const seeded = seedAndRead(backend);
        EXPECT_EQ(seeded.bundle.dimensionId, 2);
        EXPECT_EQ(seeded.bundle.context.dimensionId, 2);
        EXPECT_EQ(seeded.bundle.context.dimensionMinHeight, 0);
        EXPECT_EQ(seeded.bundle.context.dimensionMaxHeight, 256);
        EXPECT_EQ(seeded.bundle.context.dimensionName, "TheEnd");
        EXPECT_NEAR(seeded.bundle.context.y, 180.0f, 1e-3f);
    }
}

TEST(GameRuntimeRecordingBackendTest, ExtractPacketDimensionParsesChangeDimensionAndSubChunk) {
    testing::fakes::FakeGameRuntime runtime;
    GameRuntimeRecordingBackend     backend(runtime);

    EXPECT_EQ(
        backend.extractPacketDimension(core::protocol::PacketIds::ChangeDimension, changeDimensionPayload(0)),
        std::optional<int32_t>{0}
    );
    EXPECT_EQ(
        backend.extractPacketDimension(core::protocol::PacketIds::ChangeDimension, changeDimensionPayload(1)),
        std::optional<int32_t>{1}
    );
    EXPECT_EQ(
        backend.extractPacketDimension(core::protocol::PacketIds::ChangeDimension, changeDimensionPayload(2)),
        std::optional<int32_t>{2}
    );
    EXPECT_EQ(
        backend.extractPacketDimension(core::protocol::PacketIds::SubChunkPacket, subChunkPacketPayload(false, 1)),
        std::optional<int32_t>{1}
    );
    EXPECT_EQ(
        backend.extractPacketDimension(core::protocol::PacketIds::SubChunkPacket, subChunkPacketPayload(true, 2)),
        std::optional<int32_t>{2}
    );

    // Truncated payloads.
    EXPECT_FALSE(backend.extractPacketDimension(core::protocol::PacketIds::ChangeDimension, "").has_value());
    EXPECT_FALSE(
        backend.extractPacketDimension(core::protocol::PacketIds::ChangeDimension, std::string(1, '\x80')).has_value()
    );
    EXPECT_FALSE(backend.extractPacketDimension(core::protocol::PacketIds::SubChunkPacket, "").has_value());
    EXPECT_FALSE(
        backend.extractPacketDimension(core::protocol::PacketIds::SubChunkPacket, std::string(1, '\x01')).has_value()
    );

    // Unrelated packet ids.
    EXPECT_FALSE(
        backend.extractPacketDimension(core::protocol::PacketIds::SetTime, changeDimensionPayload(1)).has_value()
    );
    EXPECT_FALSE(
        backend.extractPacketDimension(core::protocol::PacketIds::StartGame, changeDimensionPayload(2)).has_value()
    );
}

TEST(GameRuntimeRecordingBackendTest, DimensionTransitionRefreshesSnapshotBoundsAndClearsStalePose) {
    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld                            = true;
    runtime.dimensionSnapshot.localDimensionId = 0;
    GameRuntimeRecordingBackend backend(runtime);

    // Seed a remembered Overworld pose at y=200 (valid in Overworld, out of range in Nether).
    seedRememberedPose(runtime, backend, 200.0f);
    auto const overworldSeed = seedAndRead(backend);
    EXPECT_TRUE(overworldSeed.hasView);
    EXPECT_EQ(overworldSeed.bundle.context.dimensionId, 0);
    EXPECT_EQ(overworldSeed.bundle.context.dimensionName, "Overworld");
    EXPECT_NEAR(overworldSeed.bundle.context.y, 200.0f, 1e-3f);

    // Transition to Nether without a live pose yet: stale Overworld pose must be cleared.
    runtime.dimensionSnapshot.localDimensionId = -1;
    backend.commitDimensionTransition(1);
    backend.onDimensionChanged(0, 1);

    ports::RecordingSnapshotBundle netherBundle;
    EXPECT_EQ(backend.stepInitialSnapshot(netherBundle, false, true, nullptr), ports::RecordingSnapshotStatus::Pending);
    runtime.dimensionSnapshot.localDimensionId = 1;
    EXPECT_EQ(backend.stepInitialSnapshot(netherBundle, false, true, nullptr), ports::RecordingSnapshotStatus::Ready);
    EXPECT_EQ(netherBundle.dimensionId, 1);
    EXPECT_EQ(netherBundle.context.dimensionId, 1);
    EXPECT_EQ(netherBundle.context.dimensionMinHeight, 0);
    EXPECT_EQ(netherBundle.context.dimensionMaxHeight, 128);
    EXPECT_EQ(netherBundle.context.dimensionName, "Nether");
    EXPECT_FALSE(netherBundle.context.hasView);
    EXPECT_NEAR(netherBundle.context.y, kDefaultSeedY, 1e-3f);

    // Transition to TheEnd with a fresh live pose.
    runtime.dimensionSnapshot.localDimensionId = 2;
    runtime.livePose                           = ports::LivePose{12.0f, 90.0f, -8.0f, 45.0f, 5.0f, 75.0f, true};
    backend.commitDimensionTransition(2);
    backend.onDimensionChanged(1, 2);

    ports::RecordingSnapshotBundle endBundle;
    EXPECT_EQ(backend.stepInitialSnapshot(endBundle, false, true, nullptr), ports::RecordingSnapshotStatus::Ready);
    EXPECT_EQ(endBundle.dimensionId, 2);
    EXPECT_EQ(endBundle.context.dimensionId, 2);
    EXPECT_EQ(endBundle.context.dimensionMinHeight, 0);
    EXPECT_EQ(endBundle.context.dimensionMaxHeight, 256);
    EXPECT_EQ(endBundle.context.dimensionName, "TheEnd");
    EXPECT_TRUE(endBundle.context.hasView);
    EXPECT_NEAR(endBundle.context.x, 12.0f, 1e-3f);
    EXPECT_NEAR(endBundle.context.y, 90.0f, 1e-3f);
    EXPECT_NEAR(endBundle.context.z, -8.0f, 1e-3f);
}

[[nodiscard]] std::string buildRuntimeIdPacketPayload(uint64_t runtimeId, std::string_view tail) {
    core::format::ByteBuffer buf;
    buf.writeUnsignedVarInt64(runtimeId);
    if (!tail.empty()) {
        buf.write(tail.data(), tail.size());
    }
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

[[nodiscard]] std::string buildCustomRuntimePacketPayload(uint64_t runtimeId, std::string_view body) {
    std::string payload(sizeof(uint64_t), '\0');
    for (std::size_t i = 0; i < sizeof(uint64_t); ++i) {
        payload[i] = static_cast<char>((runtimeId >> (i * 8u)) & 0xFFu);
    }
    payload.append(body);
    return payload;
}

TEST(DeferredSensitivePacketQueueTest, PassesUnrelatedAndRemotePacketsAndDropsFailedOrUnsupportedPackets) {
    using Decision = SensitivePacketDecision;
    testing::FakePacketCodec     codec;
    DeferredSensitivePacketQueue queue;
    ports::LocalPlayerRemapSpec  spec;
    spec.sourceUniqueId   = 42;
    spec.targetUniqueId   = 7;
    auto const  id        = protocol::PacketIds::RemoveActor;
    std::string unrelated = "block";
    EXPECT_EQ(
        codec.remapLocalPlayerPacket(protocol::PacketIds::UpdateBlock, unrelated, {}, {}).status,
        ports::LocalPlayerRemapStatus::NotApplicable
    );
    EXPECT_EQ(queue.processIncoming(protocol::PacketIds::UpdateBlock, unrelated, {}, {}, codec), Decision::PassThrough);
    EXPECT_EQ(unrelated, "block");
    auto remote = codec.encodeRemoveActor(99);
    EXPECT_EQ(queue.processIncoming(id, remote, {}, spec, codec), Decision::PassThrough);
    EXPECT_EQ(remote, codec.encodeRemoveActor(99));
    std::string malformed;
    EXPECT_EQ(queue.processIncoming(id, malformed, {}, spec, codec), Decision::Drop);
    EXPECT_EQ(queue.stats().droppedFailedCount, 1u);
    auto local = codec.encodeRemoveActor(42);
    EXPECT_EQ(queue.processIncoming(id, local, 1u, spec, codec), Decision::Drop);
    EXPECT_EQ(queue.stats().droppedFailedCount, 2u);
    EXPECT_EQ(queue.pendingCount(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, PacketLimitEvictsOldestAndDrainsResolvedInOrder) {
    testing::FakePacketCodec     codec;
    DeferredSensitivePacketQueue queue(2);
    auto const                   id = protocol::PacketIds::RemoveActor;
    for (auto actor : {11, 42, 99}) {
        auto payload = codec.encodeRemoveActor(actor);
        ASSERT_EQ(queue.processIncoming(id, payload, {}, {}, codec), SensitivePacketDecision::Deferred);
    }
    EXPECT_EQ(queue.stats().deferredCount, 3u);
    EXPECT_EQ(queue.stats().droppedOverflowCount, 1u);
    std::vector<format::SerializedPacket> ready;
    queue.drainResolved({}, codec, ready);
    EXPECT_TRUE(ready.empty());
    EXPECT_EQ(queue.pendingCount(), 2u);
    ports::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId = 42;
    spec.targetUniqueId = 7;
    queue.drainResolved(spec, codec, ready);
    ASSERT_EQ(ready.size(), 2u);
    EXPECT_EQ(ready[0].payload, codec.encodeRemoveActor(7));
    EXPECT_EQ(ready[1].payload, codec.encodeRemoveActor(99));
    EXPECT_EQ(queue.stats().flushedRemappedCount, 1u);
    EXPECT_EQ(queue.stats().flushedRemoteCount, 1u);
    EXPECT_EQ(queue.pendingCount(), 0u);
    EXPECT_EQ(queue.pendingBytes(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, ByteLimitEvictsOldestAndRejectsOversizedPackets) {
    testing::FakePacketCodec     codec;
    DeferredSensitivePacketQueue queue(8, 4);
    auto const                   enqueue = [&](std::string payload) {
        return queue.processIncoming(protocol::PacketIds::RemoveActor, payload, {}, {}, codec);
    };
    EXPECT_EQ(enqueue("ab"), SensitivePacketDecision::Deferred);
    EXPECT_EQ(enqueue("cd"), SensitivePacketDecision::Deferred);
    EXPECT_EQ(queue.pendingBytes(), 4u);
    EXPECT_EQ(enqueue("xyz"), SensitivePacketDecision::Deferred);
    EXPECT_EQ(queue.stats().droppedOverflowCount, 2u);
    EXPECT_EQ(enqueue("large"), SensitivePacketDecision::Drop);
    EXPECT_EQ(queue.stats().droppedOverflowCount, 3u);
    EXPECT_EQ(queue.pendingBytes(), 3u);
    EXPECT_EQ(queue.dropAllUnresolved(), 1u);
    EXPECT_EQ(queue.stats().droppedUnresolvedCount, 1u);
    EXPECT_EQ(queue.pendingCount(), 0u);
    EXPECT_EQ(queue.pendingBytes(), 0u);
}

TEST(DeferredSensitivePacketQueueTest, HoldsResolvedPacketsUntilDimensionPromotionOrDiscard) {
    testing::FakePacketCodec     codec;
    DeferredSensitivePacketQueue queue;
    for (int dim : {1, 2, 3}) {
        auto payload = codec.encodeRemoveActor(dim);
        ASSERT_EQ(
            queue.processIncoming(protocol::PacketIds::RemoveActor, payload, {}, {}, codec, dim),
            SensitivePacketDecision::Deferred
        );
    }
    ports::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId = 1;
    spec.targetUniqueId = 7;
    std::vector<format::SerializedPacket> ready;
    queue.drainResolved(spec, codec, ready);
    EXPECT_TRUE(ready.empty());
    EXPECT_EQ(queue.pendingCount(), 3u);
    EXPECT_EQ(queue.discardStagedDimension(2), 1u);
    queue.promoteStagedDimension(1);
    EXPECT_EQ(queue.stats().droppedUnresolvedCount, 2u);
    queue.drainResolved(spec, codec, ready);
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready.front().payload, codec.encodeRemoveActor(7));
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
        invalid.dimensionId = -1;
        EXPECT_EQ(evaluateSnapshotReadiness(invalid, pending).status, waiting);
    }
}

TEST(RecordingSnapshotReadinessTest, SessionStateHonorsHeightRangeAndDegradationFlags) {
    game::SessionState session;
    session.dimensionId        = 42;
    session.dimensionName      = "Extended";
    session.dimensionMinHeight = -16;
    session.dimensionMaxHeight = 512;
    auto const fallback        = resolveRecordingDimensionInfo(session.dimensionId, &session);
    EXPECT_TRUE(fallback.valid);
    EXPECT_TRUE(fallback.degradedDimensionRange);
    EXPECT_EQ(fallback.name, "unknown:42");
    EXPECT_EQ(fallback.minHeight, -64);
    EXPECT_EQ(fallback.maxHeight, 320);
    session.hasDimensionHeightRange = true;
    for (bool degraded : {false, true}) {
        session.degradedDimensionRange = degraded;
        auto const info                = resolveRecordingDimensionInfo(session.dimensionId, &session);
        EXPECT_TRUE(info.valid);
        EXPECT_EQ(info.dimensionId, session.dimensionId);
        EXPECT_EQ(info.degradedDimensionRange, degraded);
        EXPECT_EQ(info.name, session.dimensionName);
        EXPECT_EQ(info.minHeight, -16);
        EXPECT_EQ(info.maxHeight, 512);
    }
    session.degradedDimensionRange = false;
    session.dimensionMaxHeight     = session.dimensionMinHeight;
    EXPECT_TRUE(resolveRecordingDimensionInfo(42, &session).degradedDimensionRange);
    session.dimensionName.clear();
    auto const nether = resolveRecordingDimensionInfo(1, &session);
    EXPECT_EQ(nether.name, "Nether");
    EXPECT_EQ(nether.minHeight, 0);
    EXPECT_EQ(nether.maxHeight, 128);
    EXPECT_FALSE(resolveRecordingDimensionInfo(-1, &session).valid);
}

TEST(RecordingSnapshotReadinessTest, DistinguishesInitialAndPendingDimensionSnapshots) {
    using Status   = ports::RecordingSnapshotStatus;
    using Snapshot = ports::DimensionTransitionSnapshot;
    Snapshot ready{};
    ready.localDimensionId = 0;
    ready.playerAvailable = ready.clientAvailable = ready.readyToRender = true;
    ready.loadingScreenVisible = ready.waitingForAck = false;
    for (bool pending : {false, true}) {
        EXPECT_EQ(evaluateSnapshotReadiness(false, ready, pending).status, Status::NotReady);
        EXPECT_EQ(evaluateSnapshotReadiness(true, ready, pending).status, Status::Ready);
        for (auto flag : {&Snapshot::loadingScreenVisible, &Snapshot::waitingForAck}) {
            auto snapshot  = ready;
            snapshot.*flag = true;
            EXPECT_EQ(evaluateSnapshotReadiness(true, snapshot, pending).status, Status::Pending);
        }
        auto const waiting = pending ? Status::Pending : Status::NotReady;
        for (auto flag : {&Snapshot::playerAvailable, &Snapshot::clientAvailable, &Snapshot::readyToRender}) {
            auto snapshot  = ready;
            snapshot.*flag = false;
            EXPECT_EQ(evaluateSnapshotReadiness(true, snapshot, pending).status, waiting);
        }
        auto unknown             = ready;
        unknown.localDimensionId = -1;
        EXPECT_EQ(evaluateSnapshotReadiness(true, unknown, pending).status, waiting);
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
    ports::DimensionTransitionSnapshot runtime{};
    runtime.dimensionMinHeight = -16;
    runtime.dimensionMaxHeight = 512;
    runtime.dimensionName      = "Extended";
    for (int id : {1, 42}) {
        runtime.localDimensionId = id;
        auto const info          = resolveRecordingDimensionInfo(id, &runtime);
        EXPECT_TRUE(info.valid);
        EXPECT_FALSE(info.degradedDimensionRange);
        EXPECT_EQ(info.minHeight, -16);
        EXPECT_EQ(info.maxHeight, 512);
        EXPECT_EQ(info.name, "Extended");
    }
    runtime.dimensionMaxHeight = -16;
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

class ScopedFakePacketCodec {
public:
    ScopedFakePacketCodec() : mPrevious(ports::tryPacketCodec()) { ports::setPacketCodec(&mCodec); }
    ~ScopedFakePacketCodec() { ports::setPacketCodec(mPrevious); }

    ScopedFakePacketCodec(ScopedFakePacketCodec const&)            = delete;
    ScopedFakePacketCodec& operator=(ScopedFakePacketCodec const&) = delete;

private:
    testing::FakePacketCodec mCodec;
    ports::IPacketCodec*     mPrevious;
};

[[nodiscard]] std::string fullChunkAt(int32_t dimension, std::string_view state, bool cached = false) {
    format::ByteBuffer buf;
    buf.writeVarInt(2);
    buf.writeVarInt(3);
    buf.writeVarInt(dimension);
    buf.writeUnsignedVarInt(1);
    buf.writeBool(false); // Request mode
    buf.writeBool(cached);
    buf.writeString(state);
    return std::string(buf.view());
}

[[nodiscard]] std::string subChunkAt(int32_t dimension, std::string_view state, bool includeFailure = false) {
    std::vector<ports::SubChunkEntryData> entries;
    if (!state.empty()) {
        auto& entry              = entries.emplace_back();
        entry.coord              = {dimension, 2, 4, 3};
        entry.result             = ports::kSubChunkResultSuccess;
        entry.serializedSubChunk = std::string(state);
    }
    if (includeFailure) {
        auto& entry  = entries.emplace_back();
        entry.coord  = {dimension, 2, 5, 3};
        entry.result = 2;
    }
    return ports::packetCodec().encodeSubChunkPacket(dimension, 2, 4, 3, entries);
}

TEST(PassiveWorldCacheTest, CoordinateDedupKeepsLatestStateAcrossRevertsAndIsolatesDimensions) {
    ScopedFakePacketCodec const codec;
    for (auto const id : {protocol::PacketIds::FullChunkData, protocol::PacketIds::SubChunkPacket}) {
        PassiveWorldCache cache;
        auto const        packet = id == protocol::PacketIds::FullChunkData ? fullChunkAt : subChunkAt;
        auto const        a      = packet(0, "A", false);
        auto const        b      = packet(0, "B", false);
        auto const        other  = packet(1, "other", false);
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
    ScopedFakePacketCodec const codec;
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
    ScopedFakePacketCodec const codec;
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
    ScopedFakePacketCodec const   codec;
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

TEST(GameRuntimeRecordingBackendTest, VerifiedLiveIdentityCompletesMissingHandshakeAndResolvesConflicts) {
    ScopedFakePacketCodec const     codec;
    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);
    using Uuid = std::array<uint8_t, 16>;
    Uuid const first{0x11}, second{0x22};
    auto const expectName = [&](std::string_view expected) {
        auto const snapshot = seedAndRead(backend);
        auto const player = ports::packetCodec().parseAddPlayerHeader(snapshot.bundle.localPlayerPayload.value_or(""));
        ASSERT_TRUE(player.has_value());
        EXPECT_EQ(player->name, expected);
    };
    auto const expectUnique = [&](int64_t source, int64_t expected) {
        auto payload = ports::packetCodec().encodeRemoveActor(source);
        ASSERT_TRUE(backend.filterObservedPacket(protocol::PacketIds::RemoveActor, payload));
        EXPECT_EQ(payload, ports::packetCodec().encodeRemoveActor(expected));
    };
    auto const expectUuid = [&](Uuid const& source, Uuid const& expected) {
        auto const skin = [](Uuid const& uuid) {
            return std::string(reinterpret_cast<char const*>(uuid.data()), uuid.size()) + "skin";
        };
        auto payload = skin(source);
        ASSERT_TRUE(backend.filterObservedPacket(protocol::PacketIds::PlayerSkin, payload));
        EXPECT_EQ(payload, skin(expected));
    };

    runtime.localIdentity = {runtime.sessionId, 81, 91, first, "Live", true};
    expectName("Live");
    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 91);
    expectUnique(81, protocol::kRecordedPlayerUniqueId);
    expectUuid(first, protocol::kSyntheticRecordedPlayerUuid);

    runtime.localIdentity = {runtime.sessionId, std::nullopt, std::nullopt, first, "", true};
    observeStartGame(backend, 1, 64, 2);
    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 7);
    expectUnique(42, protocol::kRecordedPlayerUniqueId);
    expectUuid(first, protocol::kSyntheticRecordedPlayerUuid);
    backend.onIdleObservedPacket(protocol::PacketIds::PlayerList, buildPlayerListAddPayload(first, 42, "Handshake"));
    runtime.localIdentity = {runtime.sessionId, 42, std::nullopt, std::nullopt, "", true};
    expectName("Handshake");
    expectUuid(first, protocol::kSyntheticRecordedPlayerUuid);

    // A conflicting live identity must not inherit even the otherwise missing runtime ID.
    runtime.localIdentity = {runtime.sessionId, 83, std::nullopt, second, "Verified", true};
    expectName("Verified");
    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 0);
    expectUnique(42, 42);
    expectUuid(first, first);
    expectUnique(83, protocol::kRecordedPlayerUniqueId);
    expectUuid(second, protocol::kSyntheticRecordedPlayerUuid);

    runtime.localIdentity.runtimeId = 93;
    expectName("Verified");
    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 93);
    ++runtime.sessionId; // The live snapshot still belongs to the previous world.
    backend.onWorldSessionChanged(runtime.sessionId);
    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 0);
    expectName("Player");
    auto staleRemove = ports::packetCodec().encodeRemoveActor(83);
    auto staleSkin   = std::string(reinterpret_cast<char const*>(second.data()), second.size()) + "skin";
    EXPECT_FALSE(backend.filterObservedPacket(protocol::PacketIds::RemoveActor, staleRemove));
    EXPECT_FALSE(backend.filterObservedPacket(protocol::PacketIds::PlayerSkin, staleSkin));
    EXPECT_EQ(backend.sensitivePacketStats().deferredCount, 2u);
}

TEST(GameRuntimeRecordingBackendTest, ComponentWiseFiniteLivePosePreservesValidComponentsAndSkipsIncomplete) {
    ScopedFakePacketCodec const                  codec;
    testing::fakes::FakePlatformHost             host;
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);
    testing::fakes::FakeGameRuntime              runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);
    float const                 nan = std::numeric_limits<float>::quiet_NaN();
    backend.onIdleObservedPacket(protocol::PacketIds::StartGame, startGamePayload(nan, 64, 2, 12, nan));
    auto const seeded = seedAndRead(backend);
    expectDefaultSeed(seeded);
    EXPECT_FLOAT_EQ(seeded.bundle.context.yaw, 0.0f);
    EXPECT_FLOAT_EQ(seeded.bundle.context.pitch, 0.0f);

    auto& pose = runtime.livePose;
    pose       = {.x = 1, .y = 70, .z = 3, .valid = false, .hasPosition = true, .hasRotation = false};
    ports::RecordingTickDelta incomplete;
    backend.collectTickStateDelta(incomplete, nullptr);
    EXPECT_TRUE(incomplete.entityMoves.empty());
    EXPECT_FALSE(incomplete.cameraSample.has_value());

    auto const expectMove = [&](float x) {
        ports::RecordingTickDelta delta;
        backend.collectTickStateDelta(delta, nullptr);
        ASSERT_EQ(delta.entityMoves.size(), 1u);
        auto const& move = delta.entityMoves.front();
        EXPECT_FLOAT_EQ(move.x, x);
        EXPECT_FLOAT_EQ(move.yaw, 35.0f);
        EXPECT_FLOAT_EQ(move.pitch, -8.0f);
        EXPECT_FALSE(move.onGround);
    };
    pose.valid = pose.hasRotation = pose.hasGrounded = true;
    pose.onGround                                    = false;
    pose.yaw                                         = 35;
    pose.pitch                                       = -8;
    expectMove(1);
    pose.x     = 2;
    pose.valid = pose.hasRotation = false;
    pose.yaw = pose.pitch = 0;
    expectMove(2);
    pose.x     = 3;
    pose.valid = pose.hasRotation = true;
    pose.yaw                      = nan;
    expectMove(3);
}

TEST(GameRuntimeRecordingBackendTest, FilterObservedPacketDropsBlobTerrainAndTracksFilteredSubChunks) {
    ScopedFakePacketCodec const                  codec;
    testing::fakes::FakePlatformHost             host;
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);
    testing::fakes::FakeGameRuntime              runtime;
    GameRuntimeRecordingBackend                  backend(runtime);
    auto                                         blob    = fullChunkAt(0, "blob", true);
    auto                                         failed  = subChunkAt(0, "", true);
    auto                                         partial = subChunkAt(0, "valid", true);
    EXPECT_FALSE(backend.filterObservedPacket(protocol::PacketIds::FullChunkData, blob));
    EXPECT_FALSE(backend.filterObservedPacket(protocol::PacketIds::SubChunkPacket, failed));
    ASSERT_TRUE(backend.filterObservedPacket(protocol::PacketIds::SubChunkPacket, partial));
    EXPECT_EQ(partial, subChunkAt(0, "valid"));
    auto const stats = backend.terrainStats();
    EXPECT_EQ(stats.degradedBlobTerrainPackets, 1u);
    EXPECT_EQ(stats.degradedInvalidTerrainPackets, 1u);
    EXPECT_EQ(stats.filteredSubChunkPackets, 1u);
    EXPECT_EQ(stats.droppedSubChunkEntries, 1u);

    observeStartGame(backend, 1, 64, 2);
    auto sensitive = ports::packetCodec().encodeRemoveActor(42);
    EXPECT_FALSE(backend.filterObservedPacket(protocol::PacketIds::RemoveActor, sensitive, 1u));
    ASSERT_TRUE(backend.filterObservedPacket(protocol::PacketIds::RemoveActor, sensitive, 0u));
    EXPECT_EQ(sensitive, ports::packetCodec().encodeRemoveActor(protocol::kRecordedPlayerUniqueId));
}

TEST(GameRuntimeRecordingBackendTest, FiltersMovementCustomConfigAndRefreshesRotationPose) {
    struct ScopedIgnoredCustomPacketsReset {
        ~ScopedIgnoredCustomPacketsReset() { packet::setIgnoredCustomPackets({}); }
    } const resetIgnored;

    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    GameRuntimeRecordingBackend backend(runtime);

    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 0);
    observeStartGame(backend, 2.0f, 70.0f, -4.0f);
    EXPECT_EQ(backend.currentLocalPlayerRuntimeId(), 7);

    // Local movement packets (runtimeId=7) are dropped; remote movement packets are forwarded.
    for (uint16_t const moveId : {
             core::protocol::PacketIds::MovePlayer,
             core::protocol::PacketIds::MoveAbsoluteActor,
             core::protocol::PacketIds::MoveDeltaActor,
         }) {
        std::string localMove = buildRuntimeIdPacketPayload(7ULL, "local_move");
        EXPECT_FALSE(backend.filterObservedPacket(moveId, localMove));

        std::string       remoteMove         = buildRuntimeIdPacketPayload(999ULL, "remote_move");
        std::string const expectedRemoteMove = remoteMove;
        EXPECT_TRUE(backend.filterObservedPacket(moveId, remoteMove));
        EXPECT_EQ(remoteMove, expectedRemoteMove);
    }

    // SnapshotLatest / SnapshotSequence go to passive cache without timeline double-write.
    std::string cmdsPayload = "cmds_v1";
    EXPECT_FALSE(backend.filterObservedPacket(core::protocol::PacketIds::AvailableCommands, cmdsPayload));
    std::string craftPayload = "craft_v1";
    EXPECT_FALSE(backend.filterObservedPacket(core::protocol::PacketIds::CraftingData, craftPayload));
    EXPECT_TRUE(backend.hasPassiveCacheData());

    // CustomRuntimePacket filters levilamina:register and configured ignored packets.
    std::string registerPkt =
        buildCustomRuntimePacketPayload(packet::hashCustomPacketId("levilamina:register", 0), "reg");
    EXPECT_FALSE(backend.filterObservedPacket(core::protocol::PacketIds::CustomRuntimePacket, registerPkt));

    std::string keepPkt = buildCustomRuntimePacketPayload(packet::hashCustomPacketId("custom:keep", 0), "keep");
    EXPECT_TRUE(backend.filterObservedPacket(core::protocol::PacketIds::CustomRuntimePacket, keepPkt));

    packet::setIgnoredCustomPackets({"custom:drop@2"});
    std::string dropPkt = buildCustomRuntimePacketPayload(packet::hashCustomPacketId("custom:drop", 2), "drop");
    EXPECT_FALSE(backend.filterObservedPacket(core::protocol::PacketIds::CustomRuntimePacket, dropPkt));
    EXPECT_TRUE(backend.filterObservedPacket(core::protocol::PacketIds::CustomRuntimePacket, keepPkt));
    packet::setIgnoredCustomPackets({});

    // stepRotationSnapshot refreshes out.localPlayerPayload from latest collectTickStateDelta pose.
    backend.onRecordingStarted({}, {});
    runtime.livePose = ports::LivePose{15.5f, 82.0f, -24.25f, 135.0f, -12.0f, 70.0f, true};
    ports::RecordingTickDelta delta;
    backend.collectTickStateDelta(delta, nullptr);

    ports::RecordingSnapshotBundle rotBundle;
    EXPECT_EQ(backend.stepRotationSnapshot(rotBundle, false, nullptr), ports::RecordingSnapshotStatus::Ready);
    auto const parsed = ports::packetCodec().parseAddPlayerHeader(rotBundle.localPlayerPayload.value_or(""));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_NEAR(parsed->x, 15.5f, 1e-3f);
    EXPECT_NEAR(parsed->y, 82.0f - core::camera::kPlayerEyeHeight, 1e-3f);
    EXPECT_NEAR(parsed->z, -24.25f, 1e-3f);
    EXPECT_NEAR(parsed->yaw, 135.0f, 1e-3f);
    EXPECT_NEAR(parsed->pitch, -12.0f, 1e-3f);
}

struct FakeNativeWorldSnapshotSource final : ports::INativeWorldSnapshotSource {
    int                      aborts{};
    bool                     advanced = true, released = false, discarded = false;
    std::string              registry = "synthetic-1";
    std::vector<std::string> registries;

    std::string currentWorldName() const override { return "Native world"; }
    bool        isInWorldForThumbnail() const noexcept override { return false; }
    bool        supportsPersistentCrossVersion() const noexcept override { return advanced; }
    bool        supportsAsyncExport() const noexcept override { return advanced; }
    std::optional<format::SerializedPacket> synthesizeItemRegistryPacket() const override {
        return format::SerializedPacket{protocol::PacketIds::ItemRegistryPacket, registry};
    }
    void                           onRecordingStarted(ports::RecordingSessionIdentity const&) override {}
    void                           onRecordingStopped() override {}
    void                           onRecordingAborted() override { ++aborts; }
    ports::RecordingSnapshotStatus stepInitialSnapshot(
        ports::NativeSnapshotRequest const& request,
        ports::RecordingSnapshotBundle&     out,
        std::string*
    ) override {
        registries.clear();
        for (auto const& packet : request.configurationPackets) {
            if (packet.packetId == protocol::PacketIds::ItemRegistryPacket) registries.push_back(packet.payload);
        }
        out.configurationPackets = request.configurationPackets;
        return ports::RecordingSnapshotStatus::Ready;
    }
    bool beginRotationSnapshot(ports::NativeSnapshotRequest const&, std::string*) override { return true; }
    ports::RecordingSnapshotStatus stepRotationSnapshot(
        ports::NativeSnapshotRequest const&,
        ports::RecordingSnapshotBundle&,
        bool,
        std::string*
    ) override {
        return ports::RecordingSnapshotStatus::Ready;
    }
    void discardRotationSnapshot() override { discarded = true; }
    void releaseWorkerPool() override { released = true; }
};

struct FakeNativeSnapshotState final : ports::INativeSnapshotState {
    uint64_t session{};
    int32_t  from{}, to{};
    void     markColumnsDirtyFromPacket(uint16_t, std::string_view) override {}
    void     invalidateSnapshotCache() override {}
    void     onDimensionChanged(int32_t oldId, int32_t newId) override {
        from = oldId;
        to   = newId;
    }
    void onWorldSessionChanged(uint64_t id) override { session = id; }
};

struct FakeNativeEntitySampler final : ports::INativeEntitySampler {
    std::vector<uint16_t> observed;
    void                  onRecordingStarted(ports::RecordingSessionIdentity const&) override {}
    void                  onRecordingStopped() override {}
    void                  clearTickStateCaches() override {}
    void                  onChunkSnapshotCommitted(ports::RecordingSnapshotBundle const&) override {}
    void                  observePacketForPersistentUpdates(
                         uint16_t id,
                         std::string_view,
                         int32_t,
                         ports::LocalPlayerRemapSpec const&,
                         std::optional<int32_t>
                     ) override {
        observed.push_back(id);
    }
    void promoteStagedPersistentUpdates(int32_t) override {}
    void discardStagedPersistentUpdates(std::optional<int32_t>) override {}
    void drainPersistentUpdates(ports::RecordingTickDelta&) override {}
    void collectLiveEntityDelta(
        ports::RecordingTickDelta&,
        ports::LivePose const*,
        ports::LocalPlayerRemapSpec const&
    ) override {}
};

struct FakeNativeViewSampler final : ports::INativeViewSampler {
    ports::RecordingViewRotation                readLocalViewRotation() const override { return {17, 93, true}; }
    int                                         localViewSampleRate() const noexcept override { return 80; }
    std::optional<ports::RecordingCameraSample> captureCameraSample(ports::LivePose const*) const override {
        return {};
    }
    void resetCameraSampleCache() override {}
};

struct FakeNativeCaptureEvents final : ports::INativeCaptureEvents {
    bool active{};
    void setLocalViewFrameSink(LocalViewFrameSink) override {}
    void setSynthesizedPacketSink(SynthesizedPacketSink) override {}
    void setDimensionTransitionSink(DimensionTransitionSink) override {}
    void setMemorySoundSink(MemorySoundSink) override {}
    void setCaptureActive(bool enabled, bool) override { active = enabled; }
};

struct FakeNativeTerrainCapture final : ports::INativeTerrainCapture {
    std::vector<format::SerializedPacket> completed;
    using Disposition       = ports::TerrainCaptureDisposition;
    Disposition disposition = Disposition::Failed;
    bool        pending{};
    ports::TerrainCaptureResult
    handleBlobDependentTerrainPacket(uint16_t id, std::string_view, std::optional<int32_t>) override {
        pending = disposition == Disposition::DeferredForReconstruction;
        if (disposition == Disposition::ReconstructedImmediate) {
            return {disposition, {{id, "immediate"}}, {"persistent-immediate"}};
        }
        return {disposition, {}, {}};
    }
    void drainReconstructedTerrain(
        std::vector<format::SerializedPacket>& packets,
        std::vector<std::string>&              chunks
    ) override {
        packets.insert(packets.end(), completed.begin(), completed.end());
        completed.clear();
        if (!pending) return;
        packets.push_back({protocol::PacketIds::FullChunkData, fullChunkAt(0, "deferred")});
        chunks.push_back("persistent-deferred");
        pending = false;
    }
    void beginDimensionTransitionStaging(int32_t) override {}
    void abortDimensionTransitionStaging() override {}
    void commitDimensionTransition(int32_t) override {}
    void clear() override {
        pending = false;
        completed.clear();
    }
};

struct FakeResourcePackSource final : ports::IResourcePackSource {
    void onRecordingStarted(std::filesystem::path const&) override {}
    void onSnapshotConfigurationPackets(std::vector<format::SerializedPacket> const&) override {}
    void onRecordingAborted() override {}
    void onPendingRecordingDiscarded() override {}
    ports::RecordingPackExportJob takePackExportJob() override { return {}; }
};

struct NativePortFixture {
    ScopedFakePacketCodec                  codec;
    testing::fakes::FakePlatformHost       host;
    testing::fakes::ScopedFakePlatformHost scopedHost{host};
    testing::fakes::FakeGameRuntime        runtime;
    FakeNativeWorldSnapshotSource          world;
    FakeNativeSnapshotState                state;
    FakeNativeEntitySampler                entities;
    FakeNativeViewSampler                  view;
    FakeNativeCaptureEvents                events;
    FakeNativeTerrainCapture               terrain;
    FakeResourcePackSource                 packs;
    ports::NativeRecordingPorts            native{&world, &state, &entities, &view, &events, &terrain, &packs};
    NativePortFixture() { runtime.inWorld = true; }
};

TEST(GameRuntimeRecordingBackendTest, FailureCancelsActiveCaptureAndAbortsOnlyOnce) {
    struct Thumbnail final : visuals::ReplayThumbnailCaptureProvider {
        uint64_t cancelled{};
        void     requestReplayThumbnailCapture() override {}
        void     cancelReplayThumbnailCapture(uint64_t session) override { cancelled = session; }
        bool     saveReplayThumbnail(std::filesystem::path const&) override { return true; }
    } thumbnail;
    NativePortFixture           f;
    GameRuntimeRecordingBackend backend(f.runtime, f.native);
    backend.setThumbnailProvider(&thumbnail);
    backend.onRecordingStarted({}, {.sessionId = 42});
    backend.requestThumbnailCapture(42);
    backend.beginDimensionTransitionStaging(1);
    f.terrain.pending = true;
    ASSERT_TRUE(f.events.active);
    backend.onRecordingFailed("write failed");
    EXPECT_FALSE(f.events.active);
    EXPECT_FALSE(f.terrain.pending);
    EXPECT_TRUE(f.world.discarded);
    EXPECT_EQ(thumbnail.cancelled, 42u);
    EXPECT_FALSE(backend.saveCapturedThumbnailPng(42, "unused.png"));
    backend.onRecordingAborted();
    EXPECT_EQ(f.world.aborts, 1);
}

TEST(GameRuntimeRecordingBackendTest, PartitionRetainsDestinationTerrainUntilCommitWithOrWithoutOpenChunk) {
    constexpr auto id = protocol::PacketIds::FullChunkData;
    for (bool keepOld : {false, true}) {
        NativePortFixture           f;
        GameRuntimeRecordingBackend backend(f.runtime, f.native);
        backend.onRecordingStarted({}, {});
        f.terrain.disposition = ports::TerrainCaptureDisposition::ReconstructedImmediate;
        auto target           = fullChunkAt(1, "blob", true);
        EXPECT_FALSE(backend.filterObservedPacket(id, target));
        auto const old         = fullChunkAt(0, "old");
        auto const destination = fullChunkAt(1, "new");
        f.terrain.completed    = {
            {id, old        },
            {id, destination}
        };
        backend.partitionDimensionTransition(0, 1, keepOld);
        ports::RecordingTickDelta before;
        backend.collectPendingPacketsDelta(before);
        ASSERT_EQ(before.packets.size(), keepOld ? 1u : 0u);
        if (keepOld) EXPECT_EQ(before.packets.front().payload, old);
        EXPECT_TRUE(before.persistentChunks.empty());
        backend.commitDimensionTransition(1);
        ports::RecordingTickDelta after;
        backend.collectPendingPacketsDelta(after);
        EXPECT_EQ(
            after.packets,
            (std::vector<format::SerializedPacket>{
                {id, "immediate"},
                {id, destination}
        })
        );
        EXPECT_EQ(after.persistentChunks, std::vector<std::string>{"persistent-immediate"});
    }
}

TEST(GameRuntimeRecordingBackendTest, NativeRecordingPortsWiringAndCapabilities) {
    NativePortFixture           f;
    GameRuntimeRecordingBackend backend(f.runtime);
    f.runtime.caps.packEmbedding = true;
    auto caps                    = backend.capabilities();
    EXPECT_FALSE(caps.requireInWorldToStart);
    EXPECT_FALSE(caps.supportsPersistentCrossVersion);
    EXPECT_FALSE(caps.supportsResourcePackEmbed);
    EXPECT_FALSE(caps.supportsAsyncExport);
    f.runtime.caps.packEmbedding = false;
    backend.setNativePorts(f.native);
    caps = backend.capabilities();
    EXPECT_TRUE(caps.requireInWorldToStart);
    EXPECT_TRUE(caps.supportsPersistentCrossVersion);
    EXPECT_FALSE(caps.supportsResourcePackEmbed);
    EXPECT_TRUE(caps.supportsAsyncExport);
    f.runtime.caps.packEmbedding = true;
    EXPECT_TRUE(backend.capabilities().supportsResourcePackEmbed);
    f.world.advanced = false;
    EXPECT_FALSE(backend.capabilities().supportsPersistentCrossVersion);
    EXPECT_FALSE(backend.capabilities().supportsAsyncExport);
    EXPECT_EQ(backend.currentWorldName(), "Native world");
    EXPECT_FALSE(backend.isInWorldForThumbnail());
    auto const rotation = backend.readLocalViewRotation();
    EXPECT_TRUE(rotation.valid);
    EXPECT_EQ(rotation.pitch, 17.f);
    EXPECT_EQ(rotation.yaw, 93.f);
    EXPECT_EQ(backend.localViewSampleRate(), 80);
    backend.releaseWorkerPool();
    backend.onWorldSessionChanged(77);
    backend.onDimensionChanged(2, 0);
    backend.discardRotationSnapshot();
    EXPECT_TRUE(f.world.released);
    EXPECT_TRUE(f.world.discarded);
    EXPECT_EQ(f.state.session, 77u);
    EXPECT_EQ(f.state.from, 2);
    EXPECT_EQ(f.state.to, 0);

    observeStartGame(backend, 1, 64, 2);
    auto checkRegistry = [&](std::string expected) {
        ports::RecordingSnapshotBundle snapshot;
        ASSERT_EQ(backend.stepInitialSnapshot(snapshot, false, false, nullptr), ports::RecordingSnapshotStatus::Ready);
        EXPECT_EQ(f.world.registries, std::vector<std::string>{expected});
    };
    backend.onRecordingStarted({}, {});
    checkRegistry("synthetic-1");
    f.world.registry = "synthetic-2";
    checkRegistry("synthetic-1");
    backend.onRecordingStopped();
    backend.onRecordingStarted({}, {});
    checkRegistry("synthetic-2");
    std::string real = "real";
    (void)backend.filterObservedPacket(protocol::PacketIds::ItemRegistryPacket, real);
    checkRegistry("real");
    backend.onRecordingStopped();
    backend.onRecordingStarted({}, {});
    checkRegistry("real");
    backend.onRecordingStopped();
}

// A1-P2-14
TEST(GameRuntimeRecordingBackendTest, IdlePausedAndActiveTerrainObservationsCountOnceEach) {
    ScopedFakePacketCodec const                  codec;
    testing::fakes::FakePlatformHost             host;
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);
    testing::fakes::FakeGameRuntime              runtime;
    GameRuntimeRecordingBackend                  backend(runtime);
    constexpr auto                               full         = protocol::PacketIds::FullChunkData;
    constexpr auto                               sub          = protocol::PacketIds::SubChunkPacket;
    auto                                         blob         = fullChunkAt(0, "blob", true);
    auto                                         failed       = subChunkAt(0, "", true);
    auto                                         partial      = subChunkAt(0, "valid", true);
    auto                                         expectCounts = [&](uint64_t count) {
        auto const stats = backend.terrainStats();
        EXPECT_EQ(stats.degradedBlobTerrainPackets, count);
        EXPECT_EQ(stats.degradedInvalidTerrainPackets, count);
        EXPECT_EQ(stats.filteredSubChunkPackets, count);
        EXPECT_EQ(stats.droppedSubChunkEntries, count);
        EXPECT_EQ(stats.degradedUnparsedTerrainPackets, 0u);
    };

    backend.onIdleObservedPacket(full, blob);
    backend.onIdleObservedPacket(sub, failed);
    backend.onIdleObservedPacket(sub, partial);
    expectCounts(1u);

    backend.onPausedObservedPacket(full, blob);
    backend.onPausedObservedPacket(sub, failed);
    backend.onPausedObservedPacket(sub, partial);
    expectCounts(2u);

    EXPECT_FALSE(backend.filterObservedPacket(full, blob));
    EXPECT_FALSE(backend.filterObservedPacket(sub, failed));
    ASSERT_TRUE(backend.filterObservedPacket(sub, partial));
    expectCounts(3u);
    backend.onPausedObservedPacket(sub, partial);
    expectCounts(3u);
}

TEST(GameRuntimeRecordingBackendTest, TerrainCaptureReconstructionAndDegradedFallback) {
    using Disposition = ports::TerrainCaptureDisposition;
    NativePortFixture f;
    constexpr auto    id = protocol::PacketIds::FullChunkData;
    for (auto mode :
         {Disposition::NotHandled,
          Disposition::DeferredForReconstruction,
          Disposition::Failed,
          Disposition::ReconstructedImmediate}) {
        auto native = f.native;
        if (mode == Disposition::NotHandled) native.terrainCapture = nullptr;
        f.terrain.disposition = mode;
        GameRuntimeRecordingBackend backend(f.runtime, native);
        backend.onRecordingStarted({}, {});
        auto blob = fullChunkAt(0, "blob", true);
        EXPECT_FALSE(backend.filterObservedPacket(id, blob));
        bool const deferred  = mode == Disposition::DeferredForReconstruction;
        bool const immediate = mode == Disposition::ReconstructedImmediate;
        EXPECT_EQ(backend.terrainStats().deferredTerrainReconstructions, deferred ? 1u : 0u);
        EXPECT_EQ(backend.terrainStats().degradedBlobTerrainPackets, deferred || immediate ? 0u : 1u);
        EXPECT_EQ(backend.terrainStats().reconstructedTerrainPackets, immediate ? 1u : 0u);
        std::vector<format::SerializedPacket> packets;
        std::vector<std::string>              chunks;
        backend.flushDeferredTerrainBeforeTick(packets, chunks);
        if (deferred || immediate) {
            std::string const kind = deferred ? "deferred" : "immediate";
            EXPECT_EQ(
                packets,
                (std::vector<format::SerializedPacket>{
                    {id, deferred ? fullChunkAt(0, kind) : kind}
            })
            );
            EXPECT_EQ(chunks, std::vector<std::string>{"persistent-" + kind});
            EXPECT_EQ(backend.terrainStats().reconstructedTerrainPackets, 1u);
            packets.clear();
            chunks.clear();
            backend.flushDeferredTerrainBeforeTick(packets, chunks);
        }
        EXPECT_TRUE(packets.empty());
        EXPECT_TRUE(chunks.empty());
        backend.onRecordingStopped();
    }
}

// A1-P2-15
TEST(GameRuntimeRecordingBackendTest, NonDefaultSerializationModeRejectedAcrossNativePorts) {
    NativePortFixture           f;
    GameRuntimeRecordingBackend backend(f.runtime, f.native);
    observeStartGame(backend, 1, 64, 2);
    backend.onRecordingStarted({}, {});
    f.entities.observed.clear();
    auto payload = ports::packetCodec().encodeRemoveActor(42);
    EXPECT_FALSE(backend.filterObservedPacket(protocol::PacketIds::RemoveActor, payload, 1u));
    EXPECT_EQ(backend.sensitivePacketStats().droppedFailedCount, 1u);
    EXPECT_TRUE(f.entities.observed.empty());
    std::string update = "mutation";
    EXPECT_TRUE(backend.filterObservedPacket(protocol::PacketIds::UpdateBlock, update));
    EXPECT_EQ(f.entities.observed, std::vector<uint16_t>{protocol::PacketIds::UpdateBlock});
    backend.onRecordingStopped();
}

} // namespace
} // namespace playback::core::recording

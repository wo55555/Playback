#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/GameRuntimeRecordingBackend.h"
#include "playback/core/recording/LocalViewTracker.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/ModDataRecorder.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/recording/RecordingNaming.h"
#include "playback/packet/CustomPacketFilter.h"
#include "playback/packet/PacketLifecycle.h"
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

#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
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

[[nodiscard]] std::string startGamePayload(float x, float y, float z) {
    core::format::ByteBuffer buf;
    buf.writeVarInt64(42);
    buf.writeUnsignedVarInt64(7ULL);
    buf.writeVarInt(1);
    buf.writeFloat(x);
    buf.writeFloat(y);
    buf.writeFloat(z);
    buf.writeFloat(0.0f);
    buf.writeFloat(90.0f);
    return std::string(buf.view());
}

void observeStartGame(GameRuntimeRecordingBackend& backend, float x, float y, float z) {
    backend.onIdleObservedPacket(core::protocol::PacketIds::StartGame, startGamePayload(x, y, z));
}

void seedRememberedPose(testing::fakes::FakeGameRuntime& runtime, GameRuntimeRecordingBackend& backend, float y) {
    runtime.livePose = ports::LivePose{1.0f, y, 2.0f, 10.0f, -5.0f, 80.0f, true};
    ports::RecordingTickDelta delta;
    backend.collectTickStateDelta(delta);
    runtime.livePose.valid = false;
}

struct SeededSnapshot {
    ports::RecordingSnapshotBundle bundle;
    bool                           hasView{false};
};

[[nodiscard]] SeededSnapshot seedAndRead(GameRuntimeRecordingBackend& backend) {
    backend.onRecordingStarted({});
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
    GameRuntimeRecordingBackend                  backend(runtime);
    observeStartGame(backend, 12.0f, kUnresolvedSpawnY, -4.0f);

    expectDefaultSeed(seedAndRead(backend));
    EXPECT_FALSE(host.logs.empty());
}

TEST(GameRuntimeRecordingBackendTest, AcceptsStartGamePoseInsideDimensionHeight) {
    testing::fakes::FakeGameRuntime runtime;
    GameRuntimeRecordingBackend     backend(runtime);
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
    GameRuntimeRecordingBackend     backend(runtime);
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
    GameRuntimeRecordingBackend     backend(runtime);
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
    runtime.livePose         = ports::LivePose{12.0f, 90.0f, -8.0f, 45.0f, 5.0f, 75.0f, true};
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

TEST(GameRuntimeRecordingBackendTest, FiltersMovementCustomConfigAndRefreshesRotationPose) {
    struct ScopedIgnoredCustomPacketsReset {
        ~ScopedIgnoredCustomPacketsReset() { packet::setIgnoredCustomPackets({}); }
    } const resetIgnored;

    testing::fakes::FakeGameRuntime runtime;
    GameRuntimeRecordingBackend     backend(runtime);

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
    backend.onRecordingStarted({});
    runtime.livePose = ports::LivePose{15.5f, 82.0f, -24.25f, 135.0f, -12.0f, 70.0f, true};
    ports::RecordingTickDelta delta;
    backend.collectTickStateDelta(delta);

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

TEST(RecordingEngineTest, AppliesReplayModeProviderAndThumbnailRequestCallback) {
    testing::ScopedTempDir                       temp("recording_engine_callbacks");
    testing::fakes::FakePlatformHost             host(temp.path());
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);

    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    runtime.caps    = ports::RuntimeCapabilities{true, true, true, true};

    RecordingEngine engine(runtime, temp.child("replays"));

    bool inReplayMode = true;
    engine.setReplayModeProvider([&]() { return inReplayMode; });
    EXPECT_TRUE(engine.isReplayMode());
    std::string err;
    EXPECT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(err.empty());

    inReplayMode = false;
    EXPECT_FALSE(engine.isReplayMode());

    int thumbnailRequests = 0;
    engine.setThumbnailCaptureCallback([]() { return std::vector<uint8_t>{1u, 2u, 3u}; });
    engine.setThumbnailRequestCallback([&]() { ++thumbnailRequests; });

    err.clear();
    ASSERT_TRUE(engine.startRecording(&err));
    for (int tick = 0; tick < RecordingEngine::THUMBNAIL_CAPTURE_TICKS; ++tick) {
        engine.onGameTick(1, 0);
    }
    EXPECT_EQ(thumbnailRequests, 1);
    engine.discard();
}

} // namespace
} // namespace playback::core::recording

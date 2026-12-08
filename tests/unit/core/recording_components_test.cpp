#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/core/recording/LocalViewTracker.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/ModDataRecorder.h"
#include "playback/core/recording/RecordingNaming.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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
    EXPECT_TRUE(recorder.record(
        "mod:state",
        ModDataRecorder::kChannelKindState,
        1u,
        kLocalPlayerRuntimeId,
        kLocalPlayerRuntimeId,
        statePayload1
    ));
    EXPECT_TRUE(recorder.record("mod:event", 0u, 2u, kRemoteActorRuntimeId, kLocalPlayerRuntimeId, eventPayload));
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
    EXPECT_EQ(batch1.dictEntries[0].kind, 1u);
    EXPECT_EQ(batch1.dictEntries[0].version, 1u);
    EXPECT_EQ(batch1.dictEntries[0].name, "mod:state");

    EXPECT_EQ(batch1.dictEntries[1].channelId, 2u);
    EXPECT_EQ(batch1.dictEntries[1].kind, 0u);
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

    EXPECT_TRUE(recorder.record("mod:hp", ModDataRecorder::kChannelKindState, 1u, 10, 10, v1Payload));
    EXPECT_TRUE(recorder.record("mod:hp", ModDataRecorder::kChannelKindState, 2u, 10, 10, v2Payload));
    EXPECT_TRUE(recorder.record("mod:fx", 0u, 1u, 10, 10, eventPayload));
    (void)recorder.takePendingBatch();

    // Act
    recorder.resetChunkDictionary();
    auto const snapshot = recorder.buildSnapshotBaselines();

    // Assert
    ASSERT_EQ(snapshot.dictEntries.size(), 1u);
    EXPECT_EQ(snapshot.dictEntries[0].channelId, 1u);
    EXPECT_EQ(snapshot.dictEntries[0].kind, 1u);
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

} // namespace
} // namespace playback::core::recording

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/DeferredSeekMoveCoalescer.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayChunkSchedule.h"
#include "playback/core/replay/ReplayConfigPacketFilter.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayModDataRouter.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/ports/ZipArchive.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

class FakeZipArchive final : public ports::IZipArchive {
public:
    void setEntry(std::string name, std::string content) {
        mEntries.insert_or_assign(std::move(name), std::move(content));
    }

    [[nodiscard]] int readEntryCallCount() const noexcept { return mReadEntryCallCount; }

    [[nodiscard]] bool hasEntry(std::filesystem::path const&, std::string_view entryName) const override {
        return mEntries.contains(std::string(entryName));
    }

    [[nodiscard]] std::optional<std::string> readEntry(
        std::filesystem::path const& /*archivePath*/,
        std::string_view entryName,
        std::size_t      maxBytes,
        std::string* /*error*/
    ) const override {
        ++mReadEntryCallCount;
        mLastEntryName = std::string(entryName);
        auto const it  = mEntries.find(mLastEntryName);
        if (it == mEntries.end() || it->second.size() > maxBytes) {
            return std::nullopt;
        }
        return it->second;
    }

    [[nodiscard]] bool replaceEntry(
        std::filesystem::path const& /*archivePath*/,
        std::string_view /*entryName*/,
        std::string_view /*content*/,
        std::string& /*error*/
    ) const override {
        return false;
    }

    [[nodiscard]] bool writeArchive(
        std::filesystem::path const& /*archivePath*/,
        std::vector<ports::ZipWriteEntry> const& /*entries*/,
        std::string& /*error*/
    ) const override {
        return false;
    }

    [[nodiscard]] std::string const& lastEntryName() const noexcept { return mLastEntryName; }

private:
    std::unordered_map<std::string, std::string> mEntries;
    mutable int                                  mReadEntryCallCount{0};
    mutable std::string                          mLastEntryName;
};

ReplayChunkSchedule makeSampleSchedule() {
    ReplayChunkSchedule                          schedule;
    std::vector<format::PlaybackChunkMeta> const chunks{
        format::PlaybackChunkMeta{.duration = 100, .forcePlaySnapshot = false},
        format::PlaybackChunkMeta{.duration = 50,  .forcePlaySnapshot = true },
        format::PlaybackChunkMeta{.duration = 30,  .forcePlaySnapshot = false},
    };
    schedule.load(chunks, 180, {100});
    return schedule;
}

constexpr keyframe::CameraRenderState followEye{2.0f, 64.0f, -3.0f, 50.0f, -30.0f, 0.0f, 70.0f};

// Check the full ray and its clipped endpoint independently of the camera output.
ReplayCameraController::CameraRayClipFn followClip(float yaw, float pitch) {
    auto eye            = followEye;
    eye.yaw             = yaw;
    eye.pitch           = pitch;
    auto const expected = keyframe::thirdPersonFollowPose(eye, nullptr);
    return [expected](auto const& anchor, auto const& target) {
        EXPECT_FLOAT_EQ(anchor.x, followEye.x);
        EXPECT_FLOAT_EQ(anchor.y, followEye.y);
        EXPECT_FLOAT_EQ(anchor.z, followEye.z);
        EXPECT_NEAR(target.x, expected.x, 0.0001f);
        EXPECT_NEAR(target.y, expected.y, 0.0001f);
        EXPECT_NEAR(target.z, expected.z, 0.0001f);
        return anchor;
    };
}

void expectClippedFollow(auto const& pose, float yaw, float pitch) {
    EXPECT_FLOAT_EQ(pose.x, followEye.x);
    EXPECT_FLOAT_EQ(pose.y, followEye.y);
    EXPECT_FLOAT_EQ(pose.z, followEye.z);
    EXPECT_FLOAT_EQ(pose.yaw, yaw);
    EXPECT_FLOAT_EQ(pose.pitch, pitch);
}

TEST(ReplayCameraControllerTest, ManualThirdPersonSeedsFromEyeOnFirstAdjustmentOrFrame) {
    ReplayCameraController camera;
    camera.setFollowRecordedPlayer(true);
    camera.setFollowThirdPerson(true);
    camera.adjustThirdPersonOrbit(10.0f, 5.0f, 0.0f, followEye);
    auto frame = camera.evaluateFrame(true, false, {}, followEye, {}, {}, {}, followClip(60.0f, -25.0f));
    EXPECT_TRUE(frame.applyOverride);
    expectClippedFollow(frame, 60.0f, -25.0f);

    camera.resetThirdPersonOrbit();
    frame = camera.evaluateFrame(true, false, {}, followEye, {}, {}, {}, followClip(followEye.yaw, followEye.pitch));
    expectClippedFollow(frame, followEye.yaw, followEye.pitch);
    EXPECT_FLOAT_EQ(camera.thirdPersonOrbitSnapshot().yaw, followEye.yaw);
    EXPECT_FLOAT_EQ(camera.thirdPersonOrbitSnapshot().pitch, followEye.pitch);
}

TEST(ReplayCameraControllerTest, CapturesClippedThirdPersonPoseBeforeFirstFrame) {
    ReplayCameraController camera;
    camera.setFollowRecordedPlayer(true);
    camera.setFollowThirdPerson(true);
    auto const pose = camera.captureClientCamera(followEye, {}, followClip(followEye.yaw, followEye.pitch));
    expectClippedFollow(pose, followEye.yaw, followEye.pitch);
}

TEST(ReplayCameraControllerTest, ThirdPersonPreviewClipsAlongSubjectViewRay) {
    namespace model = state::editing::model;
    model::EditorStateExt project;
    project.totalTicks       = 10;
    auto& track              = project.cameras.emplace_back();
    track.id                 = "camera";
    auto& clip               = track.clips.emplace_back();
    clip.inTick              = 0;
    clip.outTick             = 10;
    track.keysByTick[0].mode = model::CameraKeyframeMode::ThirdPerson;
    auto timeline            = std::make_shared<keyframe::CameraTimelineEvaluator>(project, track.id);
    ASSERT_FALSE(timeline->shotAt(1).isEvaluatorDriven());
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    ReplayCameraController camera;
    auto const             frame = camera.evaluateFrame(
        true,
        false,
        ReplaySampleTime{1, 1},
        {},
        [](auto const&, auto const&) { return followEye; },
        {},
        {},
        followClip(followEye.yaw, followEye.pitch)
    );
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    EXPECT_TRUE(frame.thirdPersonValue);
    expectClippedFollow(frame, followEye.yaw, followEye.pitch);
}

TEST(ReplayChunkScheduleTest, LocatesTicksAcrossMultiChunkScheduleAndClampsOutOfRange) {
    // Arrange
    ReplayChunkSchedule const schedule = makeSampleSchedule();

    // Assert metadata
    EXPECT_FALSE(schedule.empty());
    EXPECT_EQ(schedule.chunkCount(), 3u);
    EXPECT_EQ(schedule.totalTicks(), 180);
    EXPECT_EQ(schedule.chunkStartTick(0), 0);
    EXPECT_EQ(schedule.chunkStartTick(1), 100);
    EXPECT_EQ(schedule.chunkStartTick(2), 150);
    EXPECT_EQ(schedule.chunkDuration(1), 50);
    EXPECT_FALSE(schedule.chunkForcesSnapshot(0));
    EXPECT_TRUE(schedule.chunkForcesSnapshot(1));
    EXPECT_EQ(schedule.chunkName(1), "chunk_1.bin");
    ASSERT_EQ(schedule.dimensionTransitionTicks().size(), 1u);
    EXPECT_EQ(schedule.dimensionTransitionTicks()[0], 100);

    // Act & Assert tick locations
    auto const atStart = schedule.locateTick(0);
    EXPECT_TRUE(atStart.valid);
    EXPECT_EQ(atStart.chunkIndex, 0u);
    EXPECT_EQ(atStart.localTick, 0);

    auto const midChunk0 = schedule.locateTick(45);
    EXPECT_TRUE(midChunk0.valid);
    EXPECT_EQ(midChunk0.chunkIndex, 0u);
    EXPECT_EQ(midChunk0.localTick, 45);

    auto const endOfChunk0 = schedule.locateTick(99);
    EXPECT_TRUE(endOfChunk0.valid);
    EXPECT_EQ(endOfChunk0.chunkIndex, 0u);
    EXPECT_EQ(endOfChunk0.localTick, 99);

    auto const startOfChunk1 = schedule.locateTick(100);
    EXPECT_TRUE(startOfChunk1.valid);
    EXPECT_EQ(startOfChunk1.chunkIndex, 1u);
    EXPECT_EQ(startOfChunk1.localTick, 0);

    auto const midChunk1 = schedule.locateTick(120);
    EXPECT_TRUE(midChunk1.valid);
    EXPECT_EQ(midChunk1.chunkIndex, 1u);
    EXPECT_EQ(midChunk1.localTick, 20);

    auto const startOfChunk2 = schedule.locateTick(150);
    EXPECT_TRUE(startOfChunk2.valid);
    EXPECT_EQ(startOfChunk2.chunkIndex, 2u);
    EXPECT_EQ(startOfChunk2.localTick, 0);

    auto const atFinalTick = schedule.locateTick(180);
    EXPECT_TRUE(atFinalTick.valid);
    EXPECT_EQ(atFinalTick.chunkIndex, 2u);
    EXPECT_EQ(atFinalTick.localTick, 30);

    auto const clampedHigh = schedule.locateTick(500);
    EXPECT_TRUE(clampedHigh.valid);
    EXPECT_EQ(clampedHigh.chunkIndex, 2u);
    EXPECT_EQ(clampedHigh.localTick, 30);

    auto const clampedLow = schedule.locateTick(-25);
    EXPECT_TRUE(clampedLow.valid);
    EXPECT_EQ(clampedLow.chunkIndex, 0u);
    EXPECT_EQ(clampedLow.localTick, 0);
}

TEST(ReplayChunkScheduleTest, PlansSeekStrategiesForSameForwardBackwardCrossChunkAndUnloaded) {
    // Arrange
    ReplayChunkSchedule const schedule = makeSampleSchedule();

    // Act & Assert
    auto const noOp = schedule.planSeek(0u, 25, 25, true);
    EXPECT_EQ(noOp.strategy, SeekStrategy::NoOp);
    EXPECT_EQ(noOp.targetChunkIndex, 0u);
    EXPECT_EQ(noOp.targetLocalTick, 25);
    EXPECT_EQ(noOp.clampedGlobalTick, 25);

    auto const inPlaceForward = schedule.planSeek(0u, 25, 80, true);
    EXPECT_EQ(inPlaceForward.strategy, SeekStrategy::InPlaceForward);
    EXPECT_EQ(inPlaceForward.targetChunkIndex, 0u);
    EXPECT_EQ(inPlaceForward.targetLocalTick, 80);
    EXPECT_EQ(inPlaceForward.clampedGlobalTick, 80);

    auto const backwardSameChunk = schedule.planSeek(0u, 80, 25, true);
    EXPECT_EQ(backwardSameChunk.strategy, SeekStrategy::ReloadChunkSnapshot);
    EXPECT_EQ(backwardSameChunk.targetChunkIndex, 0u);
    EXPECT_EQ(backwardSameChunk.targetLocalTick, 25);
    EXPECT_FALSE(backwardSameChunk.forcePlaySnapshot);

    auto const crossChunk = schedule.planSeek(0u, 25, 120, true);
    EXPECT_EQ(crossChunk.strategy, SeekStrategy::ReloadChunkSnapshot);
    EXPECT_EQ(crossChunk.targetChunkIndex, 1u);
    EXPECT_EQ(crossChunk.targetLocalTick, 20);
    EXPECT_EQ(crossChunk.clampedGlobalTick, 120);
    EXPECT_TRUE(crossChunk.forcePlaySnapshot);

    auto const unloadedChunk = schedule.planSeek(0u, 25, 25, false);
    EXPECT_EQ(unloadedChunk.strategy, SeekStrategy::ReloadChunkSnapshot);
    EXPECT_EQ(unloadedChunk.targetChunkIndex, 0u);
    EXPECT_EQ(unloadedChunk.targetLocalTick, 25);
    EXPECT_FALSE(unloadedChunk.forcePlaySnapshot);
}

TEST(ReplayConfigPacketFilterTest, DeduplicatesConfigPacketsSuppressesSnapshotTracksNonConfigAndResets) {
    // Arrange
    ReplayConfigPacketFilter filter;
    constexpr uint16_t       kConfigId1   = protocol::PacketIds::BiomeDefinitionList;
    constexpr uint16_t       kConfigId2   = protocol::PacketIds::CreativeContent;
    constexpr uint16_t       kNonConfigId = 0xFFFFu;

    // Act & Assert initial config apply, failed apply retry, and deduplication
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v1"), ConfigPacketDecision::Apply);
    EXPECT_EQ(filter.appliedCount(), 0u);
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v1"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v1");
    EXPECT_EQ(filter.appliedCount(), 1u);

    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v1"), ConfigPacketDecision::SkipDuplicate);
    EXPECT_EQ(filter.appliedCount(), 1u);

    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v2"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v2");
    EXPECT_EQ(filter.appliedCount(), 1u);

    EXPECT_EQ(filter.evaluate(kConfigId2, "creative-payload"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId2, "creative-payload");
    EXPECT_EQ(filter.appliedCount(), 2u);

    // Per-packet invalidation clears only the targeted packet ID
    filter.eraseApplied(kConfigId1);
    EXPECT_EQ(filter.appliedCount(), 1u);
    EXPECT_EQ(filter.evaluate(kConfigId2, "creative-payload"), ConfigPacketDecision::SkipDuplicate);
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v2"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v2");
    EXPECT_EQ(filter.appliedCount(), 2u);

    // Snapshot suppression
    filter.setSkipCurrentSnapshotConfig(true);
    EXPECT_TRUE(filter.skipCurrentSnapshotConfig());
    EXPECT_EQ(filter.evaluate(kConfigId2, "creative-payload-2"), ConfigPacketDecision::SkipSnapshotSuppressed);

    // Non-configuration packet tracking
    filter.setSkipCurrentSnapshotConfig(false);
    EXPECT_FALSE(filter.skipCurrentSnapshotConfig());
    EXPECT_EQ(filter.evaluate(kNonConfigId, "unknown"), ConfigPacketDecision::SkipNonConfig);
    EXPECT_TRUE(filter.unknownPacketIds().empty());
    EXPECT_TRUE(filter.markUnknownSeen(kNonConfigId));
    EXPECT_EQ(filter.evaluate(kNonConfigId, "unknown-again"), ConfigPacketDecision::SkipNonConfig);
    EXPECT_FALSE(filter.markUnknownSeen(kNonConfigId));
    ASSERT_EQ(filter.unknownPacketIds().size(), 1u);
    EXPECT_EQ(filter.unknownPacketIds()[0], kNonConfigId);

    // Reset clears history
    filter.reset();
    EXPECT_EQ(filter.appliedCount(), 0u);
    EXPECT_TRUE(filter.unknownPacketIds().empty());
    EXPECT_FALSE(filter.skipCurrentSnapshotConfig());
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v2"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v2");
    EXPECT_EQ(filter.appliedCount(), 1u);

    // Seed applied hash directly and track unknown packet IDs
    filter.recordApplied(kConfigId2, "preloaded-creative");
    EXPECT_EQ(filter.appliedCount(), 2u);
    EXPECT_EQ(filter.evaluate(kConfigId2, "preloaded-creative"), ConfigPacketDecision::SkipDuplicate);

    EXPECT_TRUE(filter.markUnknownSeen(0xFFFEu));
    EXPECT_FALSE(filter.markUnknownSeen(0xFFFEu));
    ASSERT_EQ(filter.unknownPacketIds().size(), 1u);
    EXPECT_EQ(filter.unknownPacketIds()[0], 0xFFFEu);
}

TEST(ReplayModDataRouterTest, ResolvesChannelsRemapsLocalPlayerAndResetsDictionary) {
    // Arrange
    ReplayModDataRouter router;
    constexpr int64_t   kRecordedLocalActorId = 777;

    router.registerChannel(
        format::ModChannelDictEntry{
            .channelId = 1u,
            .kind      = 1u,
            .version   = 2u,
            .name      = "mod:state",
        }
    );
    router.registerChannel(
        format::ModChannelDictEntry{
            .channelId = 2u,
            .kind      = 0u,
            .version   = 5u,
            .name      = "mod:event",
        }
    );

    EXPECT_EQ(router.channelCount(), 2u);
    auto const found = router.findChannel(1u);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->name, "mod:state");
    EXPECT_EQ(found->kind, 1u);
    EXPECT_EQ(found->version, 2u);
    EXPECT_FALSE(router.findChannel(999u).has_value());

    // Act & Assert record resolution for normal actor
    auto const normalRecord = router.resolveRecord(
        format::ModDataEntry{
            .channelId      = 1u,
            .isLocalPlayer  = false,
            .actorRuntimeId = 42,
            .payload        = {1u, 2u, 3u},
    },
        kRecordedLocalActorId
    );
    ASSERT_TRUE(normalRecord.has_value());
    EXPECT_EQ(normalRecord->channelName, "mod:state");
    EXPECT_EQ(normalRecord->kind, 1u);
    EXPECT_EQ(normalRecord->version, 2u);
    EXPECT_EQ(normalRecord->actorRuntimeId, 42);
    EXPECT_FALSE(normalRecord->isLocalPlayer);
    EXPECT_EQ(normalRecord->payload, (std::vector<uint8_t>{1u, 2u, 3u}));

    // Local player remapping
    auto const localRecord = router.resolveRecord(
        format::ModDataEntry{
            .channelId      = 1u,
            .isLocalPlayer  = true,
            .actorRuntimeId = 0,
            .payload        = {9u},
        },
        kRecordedLocalActorId
    );
    ASSERT_TRUE(localRecord.has_value());
    EXPECT_EQ(localRecord->actorRuntimeId, kRecordedLocalActorId);
    EXPECT_TRUE(localRecord->isLocalPlayer);

    // Unknown channel ID
    EXPECT_FALSE(router
                     .resolveRecord(
                         format::ModDataEntry{
                             .channelId      = 999u,
                             .isLocalPlayer  = false,
                             .actorRuntimeId = 42,
                             .payload        = {},
                         },
                         kRecordedLocalActorId
                     )
                     .has_value());

    // Baseline resolution
    auto const baseline = router.resolveBaseline(
        format::ModDataEntry{
            .channelId      = 2u,
            .isLocalPlayer  = true,
            .actorRuntimeId = 0,
            .payload        = {7u, 8u},
    },
        kRecordedLocalActorId
    );
    ASSERT_TRUE(baseline.has_value());
    EXPECT_EQ(baseline->channelName, "mod:event");
    EXPECT_EQ(baseline->kind, 0u);
    EXPECT_EQ(baseline->version, 5u);
    EXPECT_EQ(baseline->actorRuntimeId, kRecordedLocalActorId);
    EXPECT_TRUE(baseline->isLocalPlayer);
    EXPECT_EQ(baseline->payload, (std::vector<uint8_t>{7u, 8u}));

    // Reset clears mappings
    router.resetChunkDictionary();
    EXPECT_EQ(router.channelCount(), 0u);
    EXPECT_FALSE(router.findChannel(1u).has_value());
    EXPECT_FALSE(router
                     .resolveRecord(
                         format::ModDataEntry{
                             .channelId      = 1u,
                             .isLocalPlayer  = false,
                             .actorRuntimeId = 42,
                             .payload        = {1u},
                         },
                         kRecordedLocalActorId
                     )
                     .has_value());
}

TEST(DeferredSeekMoveCoalescerTest, CoalescesPerActorToLatestSamplePreservingFirstSeenOrderAndDrains) {
    // Arrange
    DeferredSeekMoveCoalescer coalescer;
    EXPECT_TRUE(coalescer.empty());
    EXPECT_EQ(coalescer.size(), 0u);

    // Act
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 10, .x = 1.0f, .onGround = false});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 20, .x = 2.0f, .isPlayer = false});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 10, .x = 3.0f, .onGround = true});
    std::vector<format::EntityMoveSample> const batch{
        format::EntityMoveSample{.actorUniqueId = 30, .x = 4.0f},
        format::EntityMoveSample{.actorUniqueId = 20, .x = 5.0f, .isPlayer = true},
    };
    coalescer.recordMoves(batch);

    // Assert before drain
    EXPECT_FALSE(coalescer.empty());
    EXPECT_EQ(coalescer.size(), 3u);

    auto const drained = coalescer.takeLatestMoves();
    ASSERT_EQ(drained.size(), 3u);
    EXPECT_EQ(drained[0].actorUniqueId, 10);
    EXPECT_FLOAT_EQ(drained[0].x, 3.0f);
    EXPECT_TRUE(drained[0].onGround);

    EXPECT_EQ(drained[1].actorUniqueId, 20);
    EXPECT_FLOAT_EQ(drained[1].x, 5.0f);
    EXPECT_TRUE(drained[1].isPlayer);

    EXPECT_EQ(drained[2].actorUniqueId, 30);
    EXPECT_FLOAT_EQ(drained[2].x, 4.0f);

    // Assert drained state
    EXPECT_TRUE(coalescer.empty());
    EXPECT_EQ(coalescer.size(), 0u);
    EXPECT_TRUE(coalescer.takeLatestMoves().empty());

    // Single-actor takeEntityMove and erase preserve remaining order
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 100, .x = 10.0f});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 200, .x = 20.0f});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 300, .x = 30.0f});

    EXPECT_FALSE(coalescer.erase(999));
    EXPECT_TRUE(coalescer.erase(200));
    EXPECT_EQ(coalescer.size(), 2u);

    EXPECT_FALSE(coalescer.takeEntityMove(200).has_value());
    auto const taken = coalescer.takeEntityMove(100);
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->actorUniqueId, 100);
    EXPECT_FLOAT_EQ(taken->x, 10.0f);

    auto const remaining = coalescer.takeLatestMoves();
    ASSERT_EQ(remaining.size(), 1u);
    EXPECT_EQ(remaining[0].actorUniqueId, 300);
}

TEST(ReplayMemorySoundCacheTest, FormatsContentAddressedArchivePath) {
    EXPECT_EQ(formatMemorySoundArchivePath(0x1234abcdULL), "sounds/000000001234abcd.bin");
}

TEST(ReplayMemorySoundCacheTest, ComputesDistanceAttenuatedVolumeAndHandlesInvalidInputs) {
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

    // First-person follow and 3D passthrough bypass attenuation
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, true, false, 2.0f, 16.0f, 100.0f), 0.8f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, true, 2.0f, 16.0f, 100.0f), 0.8f);

    // Near, mid, and far quadratic falloff (nearDist = 2, farDist = 32)
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, false, 2.0f, 16.0f, 1.5f), 0.8f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, false, 2.0f, 16.0f, 17.0f), 0.2f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, false, 2.0f, 16.0f, 32.0f), 0.0f);

    // Invalid or non-finite inputs
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.0f, false, false, 2.0f, 16.0f, 5.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(-1.0f, false, false, 2.0f, 16.0f, 5.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(kNaN, false, false, 2.0f, 16.0f, 5.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.6f, false, false, 2.0f, 16.0f, -3.0f), 0.6f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.6f, false, false, 2.0f, 16.0f, kNaN), 0.6f);
}

TEST(ReplayMemorySoundCacheTest, EvictsFifoRejectsOversizedAndCachesArchiveReads) {
    // Arrange
    ReplayMemorySoundCache cache(6u);

    // Act & Assert FIFO eviction
    ASSERT_NE(cache.put(1u, {1u, 2u, 3u}), nullptr);
    ASSERT_NE(cache.put(2u, {4u, 5u, 6u}), nullptr);
    EXPECT_EQ(cache.entryCount(), 2u);
    EXPECT_EQ(cache.cachedBytes(), 6u);

    ASSERT_NE(cache.put(3u, {7u, 8u}), nullptr);
    EXPECT_EQ(cache.find(1u), nullptr);
    ASSERT_NE(cache.find(2u), nullptr);
    ASSERT_NE(cache.find(3u), nullptr);
    EXPECT_EQ(cache.entryCount(), 2u);
    EXPECT_EQ(cache.cachedBytes(), 5u);

    // Oversized single blob is rejected without evicting existing entries
    EXPECT_EQ(cache.put(4u, {1u, 2u, 3u, 4u, 5u, 6u, 7u}), nullptr);
    EXPECT_EQ(cache.entryCount(), 2u);
    EXPECT_EQ(cache.cachedBytes(), 5u);

    // Archive load hit/miss with fake IZipArchive
    FakeZipArchive     fakeArchive;
    constexpr uint64_t kArchiveHash = 0x1234abcdULL;
    fakeArchive.setEntry(formatMemorySoundArchivePath(kArchiveHash), "abcd");

    auto const* firstLoad = cache.getOrLoadFromArchive(fakeArchive, "replay.mcpr", kArchiveHash);
    ASSERT_NE(firstLoad, nullptr);
    EXPECT_EQ(*firstLoad, (std::vector<uint8_t>{'a', 'b', 'c', 'd'}));
    EXPECT_EQ(fakeArchive.readEntryCallCount(), 1);
    EXPECT_EQ(fakeArchive.lastEntryName(), "sounds/000000001234abcd.bin");

    auto const* secondLoad = cache.getOrLoadFromArchive(fakeArchive, "replay.mcpr", kArchiveHash);
    ASSERT_NE(secondLoad, nullptr);
    EXPECT_EQ(*secondLoad, (std::vector<uint8_t>{'a', 'b', 'c', 'd'}));
    EXPECT_EQ(fakeArchive.readEntryCallCount(), 1);

    EXPECT_EQ(cache.getOrLoadFromArchive(fakeArchive, "replay.mcpr", 0xdeadbeefULL), nullptr);
    EXPECT_EQ(fakeArchive.readEntryCallCount(), 2);
}

TEST(ReplayDimensionStateTest, TracksGenerationsCancelsSupersededRequestsAndCompletesCleanly) {
    // Arrange
    ReplayDimensionTransitionTracker tracker;
    auto const                       t0 = std::chrono::steady_clock::time_point{std::chrono::milliseconds{1000}};
    auto const                       t1 = t0 + std::chrono::milliseconds{250};
    auto const                       t2 = t1 + std::chrono::milliseconds{750};

    PendingSnapshotApply firstApply{
        .readerIndex           = 3,
        .followRecordedPlayer  = true,
        .serverPlayerRelocated = false,
        .dimensionGeneration   = 99,
    };

    // Act: first transition
    uint64_t const firstGeneration = tracker.beginTransition(1, firstApply, t0);

    // Assert first transition
    EXPECT_EQ(firstGeneration, 1u);
    EXPECT_EQ(tracker.generation(), 1u);
    EXPECT_TRUE(tracker.isPending());
    ASSERT_TRUE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(*tracker.pendingDimensionId(), 1);
    EXPECT_EQ(tracker.completedGeneration(), 0u);
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.startedAt(), t0);
    EXPECT_EQ(tracker.elapsedMs(t1), 250);
    ASSERT_NE(tracker.request(), nullptr);
    EXPECT_EQ(tracker.request()->generation, firstGeneration);
    EXPECT_EQ(tracker.request()->status.load(), DimensionTransitionStatus::Pending);
    EXPECT_FALSE(tracker.request()->acknowledgmentFallbackQueued.load());
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.pendingSnapshotApply()->readerIndex, 3u);
    EXPECT_TRUE(tracker.pendingSnapshotApply()->followRecordedPlayer);
    EXPECT_FALSE(tracker.pendingSnapshotApply()->serverPlayerRelocated);
    EXPECT_EQ(tracker.pendingSnapshotApply()->dimensionGeneration, firstGeneration);

    auto const firstRequest = tracker.request();

    // Act: a second transition supersedes the first
    PendingSnapshotApply secondApply{
        .readerIndex           = 7,
        .followRecordedPlayer  = false,
        .serverPlayerRelocated = true,
    };
    uint64_t const secondGeneration = tracker.beginTransition(-1, secondApply, t1);

    // Assert the superseded request is cancelled and generation is monotonic
    EXPECT_EQ(secondGeneration, 2u);
    EXPECT_EQ(tracker.generation(), 2u);
    EXPECT_GT(secondGeneration, firstGeneration);
    EXPECT_EQ(firstRequest->status.load(), DimensionTransitionStatus::Cancelled);
    EXPECT_NE(tracker.request(), firstRequest);
    ASSERT_NE(tracker.request(), nullptr);
    EXPECT_EQ(tracker.request()->generation, secondGeneration);
    EXPECT_EQ(tracker.request()->status.load(), DimensionTransitionStatus::Pending);
    EXPECT_TRUE(tracker.isPending());
    ASSERT_TRUE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(*tracker.pendingDimensionId(), -1);
    EXPECT_EQ(tracker.elapsedMs(t2), 750);
    EXPECT_EQ(tracker.settledUpdates(), 0);
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.pendingSnapshotApply()->readerIndex, 7u);
    EXPECT_TRUE(tracker.pendingSnapshotApply()->serverPlayerRelocated);
    EXPECT_EQ(tracker.pendingSnapshotApply()->dimensionGeneration, secondGeneration);

    tracker.setSettledUpdates(2);
    EXPECT_EQ(tracker.settledUpdates(), 2);

    RecordedDimensionHeightRange const rangeA{-64, 320};
    RecordedDimensionHeightRange const rangeB{-64, 320};
    RecordedDimensionHeightRange const rangeC{0, 256};
    EXPECT_EQ(rangeA, rangeB);
    EXPECT_FALSE(rangeA == rangeC);

    RecordedDimensionDataPayload payload{"dim-data", false};
    EXPECT_EQ(payload.payload, "dim-data");
    EXPECT_FALSE(payload.applied);
    payload.applied = true;
    EXPECT_TRUE(payload.applied);

    // Act: complete the active generation
    tracker.markCompleted(secondGeneration);

    // Assert completion clears the in-flight state but keeps the completed generation
    EXPECT_FALSE(tracker.isPending());
    EXPECT_FALSE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_FALSE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.completedGeneration(), secondGeneration);
    EXPECT_EQ(tracker.generation(), secondGeneration);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(firstRequest->status.load(), DimensionTransitionStatus::Cancelled);

    // Act: reset drops completed generation and the counter
    tracker.reset();

    // Assert a clean slate, then a fresh transition starts at generation 1 again
    EXPECT_FALSE(tracker.isPending());
    EXPECT_EQ(tracker.generation(), 0u);
    EXPECT_EQ(tracker.completedGeneration(), 0u);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(tracker.request(), nullptr);

    uint64_t const restarted = tracker.beginTransition(2, PendingSnapshotApply{}, t2);
    EXPECT_EQ(restarted, 1u);
    EXPECT_TRUE(tracker.isPending());
    EXPECT_EQ(tracker.elapsedMs(t2 + std::chrono::milliseconds{40}), 40);

    // Cancel without completing leaves the completed generation untouched
    tracker.markCompleted(restarted);
    EXPECT_EQ(tracker.completedGeneration(), restarted);
    uint64_t const third = tracker.beginTransition(3, PendingSnapshotApply{.readerIndex = 1}, t2);
    EXPECT_EQ(third, 2u);
    tracker.cancelActive();
    EXPECT_FALSE(tracker.isPending());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_FALSE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.completedGeneration(), restarted);
    EXPECT_EQ(tracker.generation(), 2u);

    // Superseding bumps the generation and drops the request without clearing a queued snapshot
    uint64_t const superseded = tracker.beginTransition(4, PendingSnapshotApply{.readerIndex = 5}, t2);
    EXPECT_EQ(superseded, 3u);
    tracker.mutablePendingSnapshotApply() = PendingSnapshotApply{.readerIndex = 9, .dimensionGeneration = superseded};
    tracker.supersede();
    EXPECT_FALSE(tracker.isPending());
    EXPECT_FALSE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_EQ(tracker.generation(), 4u);
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(tracker.completedGeneration(), restarted);
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.pendingSnapshotApply()->readerIndex, 9u);

    // The following transition skips the generation the supersede consumed
    uint64_t const afterSupersede = tracker.beginTransition(5, PendingSnapshotApply{}, t2);
    EXPECT_EQ(afterSupersede, 5u);
    EXPECT_EQ(tracker.generation(), 5u);

    // cancelIfPending only wins while the request is still Pending, and clears the queued snapshot
    EXPECT_TRUE(tracker.cancelIfPending());
    EXPECT_FALSE(tracker.isPending());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_FALSE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.generation(), 5u);
    EXPECT_FALSE(tracker.cancelIfPending());

    uint64_t const dispatched        = tracker.beginTransition(6, PendingSnapshotApply{.readerIndex = 2}, t2);
    auto const     dispatchedRequest = tracker.request();
    ASSERT_NE(dispatchedRequest, nullptr);
    dispatchedRequest->status.store(DimensionTransitionStatus::Dispatching);
    EXPECT_FALSE(tracker.cancelIfPending());
    EXPECT_EQ(tracker.request(), dispatchedRequest);
    EXPECT_TRUE(tracker.isPending());
    EXPECT_EQ(tracker.generation(), dispatched);
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());

    // noteCompleted records the generation and clears the in-flight state but keeps the request readable
    tracker.noteCompleted(dispatched);
    EXPECT_EQ(tracker.completedGeneration(), dispatched);
    EXPECT_FALSE(tracker.isPending());
    EXPECT_FALSE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(tracker.request(), dispatchedRequest);
    EXPECT_EQ(tracker.request()->generation, dispatched);
}

} // namespace
} // namespace playback::core::replay

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/RecordingWorldCapture.h"
#include "playback/ports/IArchiveEntryWriter.h"
#include "playback/ports/ImageCodec.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::core::recording {
namespace {

namespace ids = protocol::PacketIds;
using Status  = RecordingSnapshotStatus;

struct RecordingWorldCaptureTest : ::testing::Test {
    game::fake::ScopedFakeContext ctx;
    RecordingWorldCapture         capture{*ctx};
    game::SessionState            session;
    game::fake::RecordingInputs   inputs;
    RecordingSnapshotBundle       bundle;
    std::string                   error;

    void enterWorld() {
        game::fake::setAllCapabilitiesAvailable(ctx, true);
        session.guard                   = {1, 42, 0};
        session.inWorld                 = true;
        session.worldReady              = true;
        session.playerAvailable         = true;
        session.clientAvailable         = true;
        session.readyToRender           = true;
        session.hasDimensionHeightRange = true;
        session.dimensionMinHeight      = -32;
        session.dimensionMaxHeight      = 192;
        session.worldName               = "Test world";
        session.localIdentityTrusted    = true;
        session.localRuntimeId          = 123;
        game::fake::setSessionState(ctx, session);
    }

    void start() {
        enterWorld();
        capture.onRecordingStarted("stage", {17, {}});
    }

    game::fake::RecordingState state() { return game::fake::recordingState(ctx); }
};

TEST_F(RecordingWorldCaptureTest, MapsCapabilitiesAndGatesPersistentAndAsyncSupportOnWorldSnapshots) {
    auto caps = capture.capabilities();
    EXPECT_FALSE(caps.packetCapture);
    EXPECT_FALSE(caps.packetCodec);
    EXPECT_FALSE(caps.clientTick);
    EXPECT_TRUE(caps.passivePacketCache);
    EXPECT_FALSE(caps.requireInWorldToStart);
    EXPECT_FALSE(caps.supportsPersistentCrossVersion);
    EXPECT_FALSE(caps.supportsResourcePackEmbed);
    EXPECT_FALSE(caps.supportsAsyncExport);

    game::CapabilitySnapshot available;
    available.packetCapture.available    = true;
    available.packEmbedding.available    = true;
    available.asyncExport.available      = true;
    available.persistentChunks.available = true;
    game::fake::setCapabilities(ctx, available);
    caps = capture.capabilities();
    EXPECT_TRUE(caps.packetCapture);
    EXPECT_TRUE(caps.supportsResourcePackEmbed);
    EXPECT_FALSE(caps.packetCodec);
    EXPECT_FALSE(caps.clientTick);
    EXPECT_FALSE(caps.supportsAsyncExport);
    EXPECT_FALSE(caps.supportsPersistentCrossVersion);

    available.worldSnapshot.available = true;
    available.packetCodec.available   = true;
    available.clientTick.available    = true;
    game::fake::setCapabilities(ctx, available);
    caps = capture.capabilities();
    EXPECT_TRUE(caps.packetCodec);
    EXPECT_TRUE(caps.clientTick);
    EXPECT_TRUE(caps.requireInWorldToStart);
    EXPECT_TRUE(caps.supportsPersistentCrossVersion);
    EXPECT_TRUE(caps.supportsAsyncExport);
}

TEST_F(RecordingWorldCaptureTest, WaitsForLoadingAndDimensionAckBeforeRequestingSnapshot) {
    start();
    auto step = [&](bool pending) {
        game::fake::setSessionState(ctx, session);
        return capture.stepInitialSnapshot(bundle, false, pending, &error);
    };
    session.inWorld = false;
    EXPECT_EQ(step(true), Status::NotReady);
    EXPECT_FALSE(capture.isInWorld());
    session.inWorld              = true;
    session.loadingScreenVisible = true;
    EXPECT_EQ(step(false), Status::Pending);
    EXPECT_EQ(capture.stepRotationSnapshot(bundle, false, &error), Status::Pending);
    session.loadingScreenVisible   = false;
    session.waitingForDimensionAck = true;
    EXPECT_EQ(step(false), Status::Pending);
    EXPECT_FALSE(capture.beginRotationSnapshot(&error));
    session.waitingForDimensionAck = false;
    for (auto flag :
         {&game::SessionState::playerAvailable,
          &game::SessionState::clientAvailable,
          &game::SessionState::readyToRender}) {
        session.*flag = false;
        EXPECT_EQ(step(false), Status::NotReady);
        EXPECT_EQ(step(true), Status::Pending);
        session.*flag = true;
    }
    session.dimensionId = -1;
    EXPECT_EQ(step(false), Status::NotReady);
    EXPECT_EQ(step(true), Status::Pending);
    EXPECT_FALSE(state().lastRequest.has_value());
    session.dimensionId = 0;
    EXPECT_EQ(step(false), Status::Ready);
    EXPECT_TRUE(capture.isInWorldForThumbnail());
    EXPECT_EQ(capture.currentWorldName(), session.worldName);
    EXPECT_EQ(capture.currentLocalPlayerRuntimeId(), 123);
    EXPECT_EQ(capture.currentDimension().minHeight, -32);
    EXPECT_EQ(capture.currentDimension().maxHeight, 192);
}

TEST_F(RecordingWorldCaptureTest, CachesIdleAndPausedPacketsAndForwardsCaptureControls) {
    enterWorld();
    EXPECT_FALSE(capture.hasPassiveCacheData());
    capture.onIdleObservedPacket(ids::FullChunkData, "ignored");
    EXPECT_FALSE(capture.hasPassiveCacheData());
    capture.onIdleObservedPacket(ids::SetTime, "day");
    EXPECT_TRUE(capture.hasPassiveCacheData());
    capture.clearPassiveCache();
    EXPECT_FALSE(capture.hasPassiveCacheData());
    capture.setPacketCaptureEnabled(true);
    capture.onRecordingPaused(true);
    EXPECT_TRUE(state().packetCaptureEnabled);
    EXPECT_TRUE(state().paused);
    capture.onPausedObservedPacket(ids::SetTime, "night");
    EXPECT_TRUE(capture.hasPassiveCacheData());
    capture.onRecordingPaused(false);
    capture.setPacketCaptureEnabled(false);
    EXPECT_FALSE(state().paused);
    EXPECT_FALSE(state().packetCaptureEnabled);
    capture.onWorldSessionChanged(43);
    EXPECT_EQ(state().worldSessionId, 43u);
    EXPECT_FALSE(capture.hasPassiveCacheData());
}

TEST_F(RecordingWorldCaptureTest, StepsInitialSnapshotAndCommitsConvertedPackets) {
    start();
    auto& snapshot      = inputs.initialSnapshot.emplace();
    snapshot.status     = game::WorldSnapshotStatus::Pending;
    inputs.itemRegistry = game::SerializedPacketData{ids::ItemRegistryPacket, "registry", std::nullopt};
    game::fake::setRecordingInputs(ctx, inputs);
    EXPECT_EQ(capture.stepInitialSnapshot(bundle, false, true, &error), Status::Pending);
    auto request = state().lastRequest;
    ASSERT_TRUE(request.has_value());
    EXPECT_TRUE(request->pendingDimensionSnapshot);
    EXPECT_FALSE(request->finishNow);
    EXPECT_EQ(request->session.sessionId, 17u);
    EXPECT_EQ(request->remapSpec.sourceRuntimeId, session.localRuntimeId);

    snapshot.status    = game::WorldSnapshotStatus::Ready;
    snapshot.context.x = 25.0f;
    snapshot.levelChunkPackets.push_back({ids::FullChunkData, "column", std::nullopt});
    snapshot.subChunkPackets.push_back({ids::SubChunkPacket, "section", std::nullopt});
    snapshot.entityPackets.push_back({ids::AddActor, "actor", std::nullopt});
    snapshot.persistentChunks   = {"persistent"};
    snapshot.localPlayerPayload = "player";
    game::fake::setRecordingInputs(ctx, inputs);
    ASSERT_EQ(capture.stepInitialSnapshot(bundle, true, true, &error), Status::Ready);
    request = state().lastRequest;
    ASSERT_TRUE(request.has_value());
    EXPECT_TRUE(request->finishNow);
    ASSERT_EQ(bundle.configurationPackets.size(), 1u);
    EXPECT_EQ(bundle.configurationPackets.front().payload, "registry");
    ASSERT_EQ(bundle.levelChunkPackets.size(), 1u);
    EXPECT_EQ(bundle.levelChunkPackets.front().payload, "column");
    ASSERT_EQ(bundle.subChunkPackets.size(), 1u);
    EXPECT_EQ(bundle.subChunkPackets.front().payload, "section");
    ASSERT_EQ(bundle.entityPackets.size(), 1u);
    EXPECT_EQ(bundle.entityPackets.front().payload, "actor");
    EXPECT_EQ(bundle.localPlayerPayload, snapshot.localPlayerPayload);
    capture.onChunkSnapshotCommitted(bundle);
    auto const committed = state().committed;
    ASSERT_TRUE(committed.has_value());
    EXPECT_EQ(committed->status, game::WorldSnapshotStatus::Ready);
    EXPECT_FLOAT_EQ(committed->context.x, 25.0f);
    EXPECT_EQ(committed->persistentChunks, snapshot.persistentChunks);
    EXPECT_EQ(committed->localPlayerPayload, snapshot.localPlayerPayload);
}

TEST_F(RecordingWorldCaptureTest, DiscardsPendingRotationAndCompletesReplacementOnFinalPass) {
    start();
    inputs.rotationSnapshot.emplace().status = game::WorldSnapshotStatus::Pending;
    game::fake::setRecordingInputs(ctx, inputs);
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    EXPECT_EQ(capture.stepRotationSnapshot(bundle, false, &error), Status::Pending);
    EXPECT_TRUE(state().rotationGuard.has_value());
    capture.discardRotationSnapshot();
    EXPECT_FALSE(state().rotationGuard.has_value());
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    inputs.rotationSnapshot->status             = game::WorldSnapshotStatus::Ready;
    inputs.rotationSnapshot->localPlayerPayload = "rotated";
    game::fake::setRecordingInputs(ctx, inputs);
    ASSERT_EQ(capture.stepRotationSnapshot(bundle, true, &error), Status::Ready);
    EXPECT_EQ(bundle.localPlayerPayload, inputs.rotationSnapshot->localPlayerPayload);
    EXPECT_TRUE(state().finalPass);
    EXPECT_FALSE(state().rotationGuard.has_value());
    EXPECT_TRUE(state().workersActive);
    capture.releaseWorkerPool();
    EXPECT_FALSE(state().workersActive);
}

TEST_F(RecordingWorldCaptureTest, SeedsPassiveSnapshotsFromLivePoseAndLatestCachedTime) {
    enterWorld();
    auto caps                    = game::client::capabilitySnapshot(ctx);
    caps.worldSnapshot.available = false;
    game::fake::setCapabilities(ctx, caps);
    game::fake::setLiveCameraPose(
        ctx,
        {
            {3, 65, 7},
            30,
            10,
            0,
            80,
            true
    }
    );
    capture.onIdleObservedPacket(ids::SetTime, "day");
    capture.onRecordingStarted("stage", {17, {}});
    ASSERT_EQ(capture.stepInitialSnapshot(bundle, false, false, &error), Status::Ready);
    ASSERT_EQ(bundle.entityPackets.size(), 1u);
    EXPECT_EQ(bundle.entityPackets.front().payload, "day");
    EXPECT_TRUE(bundle.context.hasView);
    EXPECT_FLOAT_EQ(bundle.context.y, 65.0f);
    EXPECT_FLOAT_EQ(bundle.context.fov, 80.0f);
    ASSERT_TRUE(bundle.localPlayerPayload.has_value());
    EXPECT_FALSE(bundle.localPlayerPayload->empty());
    capture.onPausedObservedPacket(ids::SetTime, "night");
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    ASSERT_EQ(capture.stepRotationSnapshot(bundle, true, &error), Status::Ready);
    ASSERT_EQ(bundle.entityPackets.size(), 1u);
    EXPECT_EQ(bundle.entityPackets.front().payload, "night");
    EXPECT_FALSE(state().lastRequest.has_value());
    EXPECT_FALSE(state().workersActive);
}

TEST_F(RecordingWorldCaptureTest, AbortsStagingAndPromotesOnlyCommittedDimensionUpdates) {
    start();
    std::string payload                       = "time";
    inputs.persistentUpdates.persistentChunks = {"aborted"};
    game::fake::setRecordingInputs(ctx, inputs);
    capture.beginDimensionTransitionStaging(1);
    EXPECT_EQ(state().stagedDimension, 1);
    ASSERT_TRUE(capture.filterObservedPacket(ids::SetTime, payload));
    capture.abortDimensionTransitionStaging();
    EXPECT_FALSE(state().stagedDimension.has_value());
    inputs.persistentUpdates.persistentChunks = {"origin"};
    game::fake::setRecordingInputs(ctx, inputs);
    ASSERT_TRUE(capture.filterObservedPacket(ids::SetTime, payload));
    capture.partitionDimensionTransition(0, 2, false);
    EXPECT_EQ(state().stagedDimension, 2);
    inputs.persistentUpdates.persistentChunks = {"destination"};
    game::fake::setRecordingInputs(ctx, inputs);
    ASSERT_TRUE(capture.filterObservedPacket(ids::SetTime, payload));
    RecordingTickDelta delta;
    capture.collectPendingPacketsDelta(delta);
    EXPECT_TRUE(delta.persistentChunks.empty());
    capture.commitDimensionTransition(2);
    EXPECT_FALSE(state().stagedDimension.has_value());
    capture.collectPendingPacketsDelta(delta);
    EXPECT_EQ(delta.persistentChunks, inputs.persistentUpdates.persistentChunks);
    capture.onDimensionChanged(0, 2);
    auto const change = state().dimensionChange;
    ASSERT_TRUE(change.has_value());
    EXPECT_EQ(change->first, 0);
    EXPECT_EQ(change->second, 2);
}

TEST_F(RecordingWorldCaptureTest, DrainsTerrainAndPendingPacketsOnceAndSamplesRelativeToPinnedPose) {
    start();
    inputs.terrain.disposition = game::TerrainCaptureDisposition::DeferredForReconstruction;
    inputs.terrain.packets.push_back({ids::FullChunkData, "rebuilt", std::nullopt});
    inputs.terrain.persistentChunks = {"column"};
    inputs.persistentUpdates.packets.push_back({ids::UpdateBlock, "block", std::nullopt});
    inputs.liveDelta.entityMoves.emplace_back().actorUniqueId = 91;
    game::fake::setRecordingInputs(ctx, inputs);
    ASSERT_TRUE(game::isOk(game::world::handleTerrainCapturePacket(ctx, ids::FullChunkData, "queued", std::nullopt)));
    RecordingTickDelta delta;
    capture.flushDeferredTerrainBeforeTick(delta.packets, delta.persistentChunks);
    ASSERT_EQ(delta.packets.size(), 1u);
    EXPECT_EQ(delta.packets.front().payload, "rebuilt");
    EXPECT_EQ(delta.persistentChunks, inputs.terrain.persistentChunks);
    std::string payload = "time";
    ASSERT_TRUE(capture.filterObservedPacket(ids::SetTime, payload));
    capture.collectPendingPacketsDelta(delta);
    capture.collectPendingPacketsDelta(delta);
    ASSERT_EQ(delta.packets.size(), 2u);
    EXPECT_EQ(delta.packets.back().payload, "block");
    game::fake::setLiveCameraPose(
        ctx,
        {
            {10, 72, 12},
            45,
            5,
            0,
            75,
            true
    }
    );
    LivePoseSample const pinned{8, 69, 12, 30, 2, 70, true};
    capture.collectTickStateDelta(delta, &pinned);
    EXPECT_TRUE(delta.failure.empty());
    auto const pose = state().pinnedPose;
    ASSERT_TRUE(pose.has_value());
    EXPECT_FLOAT_EQ(pose->yaw, pinned.yaw);
    ASSERT_EQ(delta.entityMoves.size(), 1u);
    EXPECT_EQ(delta.entityMoves.front().actorUniqueId, 91);
    ASSERT_TRUE(delta.cameraSample.has_value());
    EXPECT_FLOAT_EQ(delta.cameraSample->offsetX, 2.0f);
    EXPECT_FLOAT_EQ(delta.cameraSample->offsetY, 3.0f);
    EXPECT_FLOAT_EQ(delta.cameraSample->viewYaw, 45.0f);
}

TEST_F(RecordingWorldCaptureTest, PreservesFirstDeltaFailureAndPropagatesSnapshotErrors) {
    start();
    game::fake::failNextRecordingCall(ctx, "drainPersistentEntityUpdates");
    RecordingTickDelta delta;
    capture.collectPendingPacketsDelta(delta);
    EXPECT_EQ(delta.failure, "drainPersistentEntityUpdates: injected failure");
    game::fake::failNextRecordingCall(ctx, "collectLiveEntityDelta");
    capture.collectTickStateDelta(delta, nullptr);
    EXPECT_EQ(delta.failure, "drainPersistentEntityUpdates: injected failure");
    game::fake::failNextRecordingCall(ctx, "stepInitialWorldSnapshot", game::ErrorCode::Busy);
    EXPECT_EQ(capture.stepInitialSnapshot(bundle, false, false, &error), Status::Pending);
    game::fake::failNextRecordingCall(ctx, "stepInitialWorldSnapshot");
    EXPECT_EQ(capture.stepInitialSnapshot(bundle, true, false, &error), Status::Failed);
    EXPECT_EQ(error, "injected failure");
}

struct ScopedThumbnailCodec final : ports::IImageCodec {
    struct EncodeObserved {};

    ports::IImageCodec* const       previous = ports::tryImageCodec();
    mutable unsigned                writes{};
    mutable std::filesystem::path   outPath;
    mutable ports::DecodedRgbaImage image;
    mutable std::uint32_t           pitch{};
    mutable bool                    alpha{};

    ScopedThumbnailCodec() { ports::setImageCodec(this); }
    ~ScopedThumbnailCodec() override { ports::setImageCodec(previous); }
    ScopedThumbnailCodec(ScopedThumbnailCodec const&)            = delete;
    ScopedThumbnailCodec& operator=(ScopedThumbnailCodec const&) = delete;

    bool encodeRgbaPngToFile(
        std::filesystem::path const& output,
        std::uint32_t                width,
        std::uint32_t                height,
        std::uint8_t const*          rgba,
        std::uint32_t                rowPitch,
        bool                         keepAlpha
    ) const override {
        ++writes;
        outPath      = output;
        image.width  = width;
        image.height = height;
        pitch        = rowPitch;
        alpha        = keepAlpha;
        if (rgba) image.rgba.assign(rgba, rgba + std::uint64_t{width} * height * 4u);
        // Both return values trigger filesystem operations (rename or remove) in the caller.
        throw EncodeObserved{};
    }

    bool decodePngToRgba(
        std::span<std::uint8_t const>,
        ports::DecodedRgbaImage&,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t
    ) const override {
        return false;
    }
};

TEST_F(RecordingWorldCaptureTest, ThumbnailProviderIsIndependentOfScreenPreview) {
    ScopedThumbnailCodec     codec;
    game::CapabilitySnapshot caps;
    caps.screenPreview.available = true;
    game::fake::setCapabilities(ctx, caps);
    game::fake::setFrameCaptureAvailable(ctx, false);
    EXPECT_FALSE(capture.hasThumbnailProvider());

    caps.screenPreview.available = false;
    game::fake::setCapabilities(ctx, caps);
    game::fake::setFrameCaptureAvailable(ctx, true);
    EXPECT_TRUE(capture.hasThumbnailProvider());
}

TEST_F(RecordingWorldCaptureTest, RejectsLateThumbnailReceiptAndEncodesOnlyFreshFrame) {
    enterWorld();
    game::fake::setFrameCaptureAvailable(ctx, true);
    ScopedThumbnailCodec        codec;
    std::filesystem::path const path{"thumbnail.png"};
    ASSERT_TRUE(capture.hasThumbnailProvider());
    capture.requestThumbnailCapture(17);
    capture.cancelThumbnailCapture(17);
    ASSERT_TRUE(game::fake::completeNextFrameCapture(ctx));
    EXPECT_FALSE(capture.saveCapturedThumbnailPng(17, path));
    EXPECT_EQ(codec.writes, 0u);
    capture.requestThumbnailCapture(17);
    ASSERT_TRUE(game::fake::completeNextFrameCapture(ctx));
    EXPECT_FALSE(capture.saveCapturedThumbnailPng(18, path));
    EXPECT_EQ(codec.writes, 0u);
    ASSERT_THROW((void)capture.saveCapturedThumbnailPng(17, path), ScopedThumbnailCodec::EncodeObserved);
    EXPECT_EQ(codec.outPath, std::filesystem::path{"thumbnail.png.tmp"});
    EXPECT_EQ(codec.image.width, 640u);
    EXPECT_EQ(codec.image.height, 360u);
    EXPECT_EQ(codec.pitch, 640u * 4u);
    EXPECT_FALSE(codec.alpha);
    EXPECT_EQ(codec.image.rgba, std::vector<std::uint8_t>(640u * 360u * 4u, 0));
    EXPECT_FALSE(capture.saveCapturedThumbnailPng(17, path));
    EXPECT_EQ(codec.writes, 1u);
}

struct PackWriter final : ports::IArchiveEntryWriter {
    std::string               name;
    std::vector<std::uint8_t> bytes;

    bool writeBuffer(std::string_view entry, std::span<std::uint8_t const> data, ports::ArchiveCompression) override {
        name = entry;
        bytes.assign(data.begin(), data.end());
        return true;
    }
    bool writeFile(std::string_view, std::filesystem::path const&, ports::ArchiveCompression) override { return false; }
};

TEST_F(RecordingWorldCaptureTest, TransfersPackExportOnceAndCancelsCaptureOnAbort) {
    enterWorld();
    constexpr char staging[] = "virtual/staging";
    capture.onRecordingStarted(staging, {17, {}});
    inputs.packCount   = 1;
    inputs.packEntries = {
        {"packs/data", {1, 0, 255}}
    };
    game::fake::setRecordingInputs(ctx, inputs);
    capture.onSnapshotConfigurationPackets({
        {ids::ResourcePacksInfo, std::string("a\0b", 3)}
    });
    auto const active = state();
    ASSERT_TRUE(active.stagingDir.has_value());
    EXPECT_EQ(*active.stagingDir, staging);
    ASSERT_EQ(active.configPackets.size(), 1u);
    EXPECT_EQ(active.configPackets.front().first, ids::ResourcePacksInfo);
    EXPECT_EQ(active.configPackets.front().second, (std::vector<std::uint8_t>{'a', 0, 'b'}));
    auto job = capture.takePackExportJob();
    ASSERT_TRUE(static_cast<bool>(job.finalizeStagedPacks));
    ASSERT_TRUE(static_cast<bool>(job.writeResourcePacks));
    EXPECT_FALSE(static_cast<bool>(capture.takePackExportJob().writeResourcePacks));
    PackWriter writer;
    job.finalizeStagedPacks(staging);
    auto const stats = job.writeResourcePacks(writer, staging);
    EXPECT_EQ(stats.packs, 1u);
    EXPECT_EQ(stats.entries, 1u);
    EXPECT_EQ(stats.bytes, 3u);
    EXPECT_EQ(writer.name, inputs.packEntries.front().first);
    EXPECT_EQ(writer.bytes, inputs.packEntries.front().second);
    capture.onRecordingStopped();
    EXPECT_EQ(state().stopKind, game::RecordingStopKind::Stopped);
    capture.onRecordingStarted("next", {18, {}});
    ASSERT_TRUE(state().stagingDir.has_value());
    capture.onRecordingAborted();
    auto const aborted = state();
    EXPECT_EQ(aborted.stopKind, game::RecordingStopKind::Aborted);
    EXPECT_FALSE(aborted.session.has_value());
    EXPECT_FALSE(aborted.stagingDir.has_value());
    EXPECT_TRUE(aborted.packsAborted.value_or(false));
}

} // namespace
} // namespace playback::core::recording

#pragma once

#include "playback/ports/IReplayBackend.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::testing {

// Tests override only the backend behavior they exercise.
class StubReplayBackend : public playback::ports::IReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override { return {}; }

    void                                                  setTargetGameVersion(std::string_view) override {}
    void                                                  resetWorldLifecycle() override {}
    void                                                  setPacketCaptureEnabled(bool) override {}
    [[nodiscard]] ports::LivePose                         readLivePose() const override { return {}; }
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }
    [[nodiscard]] uint64_t                                entityBindingRevision() const override { return 0; }
    void setAudioListenerSample(ports::AudioListenerSample const&) override {}
    void setSimulationPaused(bool) override {}
    void setSimulationTimeScale(float) override {}
    void clearCameraOverride() override {}
    void setThirdPerson(bool) override {}
    void setHudHidden(bool) override {}

    [[nodiscard]] bool enterReplayWorld(core::replay::ReplayWorldSpec const&, std::string*) override { return false; }
    void               leaveReplayWorld() override {}
    void               tickWorldLifecycle(float) override {}
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return {}; }
    void                                  sweepOrphanWorldsIfIdle() override {}

    void beginSnapshot(int32_t, core::format::PlaybackSnapshotContext const&) override {}
    void endSnapshot(int32_t) override {}
    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {}
    void applyLocalPlayerPayload(std::string_view) override {}
    void applyEntityMoves(std::span<core::format::EntityMoveSample const>) override {}
    void applyPersistentChunk(std::string_view) override {}
    void applyPersistentBlockUpdate(core::format::PersistentBlockUpdateEntry const&) override {}
    void applyPersistentItemUpdate(core::format::PersistentItemUpdateEntry const&) override {}
    void onTickAdvanced(int32_t, bool) override {}
    void setBulkSeekMode(bool) override {}
    void clearPendingDispatches() override {}

    void onLocalCameraOffset(ports::ReplayCameraOffsetEvent const&) override {}
    void onLocalViewSamples(std::span<ports::ReplayLocalViewSample const>) override {}
    void onMemorySound(ports::ReplayMemorySoundEvent const&) override {}
    void onModData(ports::ReplayModRecordEvent const&) override {}
    void setObserverPose(keyframe::CameraRenderState const&) override {}
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override { return std::nullopt; }
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const&, state::editing::model::Vec3 const& target) const override {
        return target;
    }
    void setTimeOfDayOverride(std::optional<double>) override {}
    void setWeatherOverride(core::replay::ReplayWeatherMode) override {}
    void setSolidSky(bool, uint32_t) override {}
    void applyEntityVisibility(state::editing::model::SceneVisibility const&, uint64_t) override {}
    void clearEntityVisibility() override {}
    void invalidateEntityVisibility() noexcept override {}
    void setFollowingRecorder(bool, bool = true) override {}
    void syncPreviewAfterSeek() override {}

    bool isReplaySettled() const override { return true; }
    void moveExportObserver(keyframe::CameraRenderState const& pose) override { setObserverPose(pose); }
    void onExportTimeline(bool) override {}

    [[nodiscard]] bool onArchiveOpened(ports::ReplayArchiveContext const&, std::string* = nullptr) override {
        return true;
    }
    [[nodiscard]] bool hasPendingReload() const noexcept override { return false; }
    [[nodiscard]] bool schedulePendingReload(std::filesystem::path const&, int, std::string* = nullptr) override {
        return true;
    }
    [[nodiscard]] bool reloadReplayResourcePacks(std::filesystem::path const&, std::string* = nullptr) override {
        return true;
    }
    void mergeCompatibilityStats(core::format::ReplayCompatibilityReport&) const override {}
    void enforceReplayWorldTime(std::optional<float> = std::nullopt) override {}
    void publishCompatSnapshot() const override {}
    [[nodiscard]] ports::SnapshotPrepareResult
    prepareSnapshot(int32_t, core::format::PlaybackSnapshotContext const&) override {
        return ports::SnapshotPrepareResult::Ready;
    }
    void applyPersistentBlockUpdates(core::format::PersistentBlockUpdates const& batch) override {
        for (auto const& entry : batch.entries) {
            applyPersistentBlockUpdate(entry);
        }
    }
    [[nodiscard]] bool shouldInterruptCurrentTick() const noexcept override { return false; }
    [[nodiscard]] bool shouldDispatchMemorySounds() const noexcept override { return true; }
    void               onPausedChanged(bool) override {}
    void               onPlaybackSpeedChanged(float) override {}
    void               onSeekRequested(int, bool, bool) override {}
    void               onSeekFinished(int, bool) override {}
    void               onExportInitFinished() override {}
    void
    onExportCompatCameraChanged(state::editing::model::CameraKeyframeMode, std::optional<std::string_view>) override {}

    [[nodiscard]] bool beginClientTick() override { return true; }
    void               endClientTick(bool) override {}
    void               onWorldReady() override {}
    [[nodiscard]] ports::InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point>, bool) override {
        return ports::InjectionDrainStatus::Idle;
    }
    [[nodiscard]] bool chunkInjectionHoldsReplay() const noexcept override { return false; }
    void               holdItemUseBetweenTicks() override {}
    void               beforePreviewTickAdvance(int) override {}
    void               afterReplayTickAdvanced(bool) override {}

    [[nodiscard]] bool                      isWaitingForScreenClose() const noexcept override { return false; }
    [[nodiscard]] bool                      isSeekDrainPending() const noexcept override { return false; }
    [[nodiscard]] ports::MutationGateStatus prepareMutationForSnapshot() override {
        return ports::MutationGateStatus::Ready;
    }
    [[nodiscard]] ports::MutationGateStatus prepareMutationForSeek(int, bool) override {
        return ports::MutationGateStatus::Ready;
    }
    [[nodiscard]] bool canRedirectSeekInPlace(int, bool) const override { return false; }
    void               onSeekRedirectedInPlace(int, bool) override {}
    [[nodiscard]] bool onSeekWindowEntered(int, int, bool) override { return false; }
    void               beforeSeekCatchUpTick(int, int, bool, bool) override {}
    [[nodiscard]] bool flushSeekLandingChunks() override { return true; }
    void               onSessionFailure(std::string_view) override {}
};

} // namespace playback::testing

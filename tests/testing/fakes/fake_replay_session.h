#pragma once

#include "playback/ports/IReplaySession.h"

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::testing::fakes {

// In-memory replay port. Defaults are inert; tests set the knobs they drive.
class FakeReplaySession final : public ports::IReplaySession {
public:
    [[nodiscard]] ports::ReplaySessionCapabilities capabilities() const noexcept override {
        return sessionCapabilities;
    }
    [[nodiscard]] ports::ServerResourcePackStatus serverResourcePackStatus() const noexcept override {
        return resourcePackStatus;
    }

    [[nodiscard]] bool                  start(std::filesystem::path const&) override { return false; }
    void                                requestStop() override {}
    [[nodiscard]] bool                  isActive() const noexcept override { return active; }
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept override { return false; }
    [[nodiscard]] bool                  isReplayWorldReady() const override { return false; }
    [[nodiscard]] bool                  isReadyForExport() const override { return readyForExport; }
    [[nodiscard]] std::filesystem::path getReplayFilePath() const override { return {}; }
    [[nodiscard]] std::string           recordedGameVersion() const override { return {}; }
    [[nodiscard]] core::format::ReplayCompatibilityReport compatibilityReport() const override { return {}; }

    [[nodiscard]] bool isPaused() const override { return paused; }
    [[nodiscard]] bool setPaused(bool next) override {
        ++setPausedCalls;
        if (!setPausedResult) return false;
        paused = next;
        return true;
    }
    [[nodiscard]] int   getCurrentTick() const override { return appliedTick; }
    [[nodiscard]] int   getAppliedReplayTick() const override { return appliedTick; }
    [[nodiscard]] int   getTotalTicks() const override { return 0; }
    [[nodiscard]] float previewPartialTick() const noexcept override { return 0.0f; }
    [[nodiscard]] bool  isSeekPending() const noexcept override { return seekPending; }
    void                requestSeek(int tick) override {
        ++seekCalls;
        lastSeekTick = tick;
    }
    [[nodiscard]] float            getPlaybackSpeed() const override { return 1.0f; }
    void                           adjustPlaybackSpeed(int) override {}
    void                           setPlaybackSpeed(float) override {}
    void                           setClipSpeedScale(float) noexcept override {}
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const override { return dimensionTransitions; }

    void setPreviewFreezeTrack(state::editing::model::FreezeTrack const&) override {}
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const&, std::string const& choice) const override {
        lastAnchorChoice = choice;
        return anchor;
    }
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const&, state::editing::model::Vec3 const& target) const override {
        ++clipCalls;
        return target;
    }
    void setShotSubject(std::optional<std::string> subject) override {
        ++shotSubjectCalls;
        shotSubject = std::move(subject);
    }
    [[nodiscard]] keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const override {
        ++thirdPersonCalls;
        auto pulled  = eye;
        pulled.z    -= 4.0f;
        return pulled;
    }
    void                                                   publishCompatSnapshot() const override { ++compatPublishes; }
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override { return std::nullopt; }
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override { return {}; }
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override { return {}; }
    void                                                   setReplaySubjectChoice(std::string) override {}
    [[nodiscard]] bool isFollowingRecordedPlayer() const noexcept override { return false; }
    void               setFollowRecordedPlayer(bool) override {}
    [[nodiscard]] bool isFollowThirdPerson() const noexcept override { return false; }
    void               setFollowThirdPerson(bool) override {}
    void               adjustThirdPersonOrbit(float, float, float) override {}
    void               adjustFreeCamera(float, float, float, float, float) override {}
    void               resetThirdPersonOrbit() override {}
    void               requestParkObserver(keyframe::CameraRenderState const&) override {}
    void               requestTeleportToRecordedPlayer() override {}
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> replayPlayers() const override { return {}; }
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> replayEntities() const override { return {}; }

    [[nodiscard]] std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept override {
        return currentViewpoint;
    }
    [[nodiscard]] std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept override {
        return exportViewpoint;
    }
    void setExportCameraViewpoint(std::optional<keyframe::CameraRenderState> viewpoint) noexcept override {
        exportViewpoint = std::move(viewpoint);
        ++setViewpointCalls;
    }
    void updateExportObserver(keyframe::CameraRenderState const&) override { ++observerUpdates; }

    [[nodiscard]] bool beginExportTimeline(int tick) override {
        ++beginTimelineCalls;
        lastTimelineTick = tick;
        return beginTimelineResult;
    }
    [[nodiscard]] bool beginExportCutSeek(int tick, bool forceSnapshot = true) override {
        ++cutSeekCalls;
        lastCutSeekTick   = tick;
        lastCutSeekForced = forceSnapshot;
        return cutSeekResult;
    }
    [[nodiscard]] ports::ReplayExportTickState prepareExportTick(int tick) override {
        ++prepareTickCalls;
        lastPrepareTick = tick;
        if (prepareTickSequence.empty()) return prepareTickResult;
        auto const result = prepareTickSequence.front();
        prepareTickSequence.erase(prepareTickSequence.begin());
        return result;
    }
    [[nodiscard]] bool finishExportTimelineInitialization() override {
        ++finishInitializationCalls;
        return finishInitializationResult;
    }
    void               endExportTimeline() override { ++endTimelineCalls; }
    [[nodiscard]] bool isDimensionTransitionPending() const noexcept override { return dimensionTransitionPending; }

    ports::ReplaySessionCapabilities           sessionCapabilities{};
    ports::ServerResourcePackStatus            resourcePackStatus{ports::ServerResourcePackStatus::None};
    bool                                       active{false};
    bool                                       readyForExport{false};
    bool                                       paused{false};
    bool                                       setPausedResult{true};
    int                                        setPausedCalls{};
    int                                        appliedTick{0};
    bool                                       seekPending{false};
    bool                                       dimensionTransitionPending{false};
    std::vector<int>                           dimensionTransitions;
    std::optional<keyframe::CameraRenderState> anchor;
    mutable std::string                        lastAnchorChoice;
    mutable int                                clipCalls{};
    int                                        shotSubjectCalls{};
    std::optional<std::string>                 shotSubject{std::string{"user"}};
    mutable int                                thirdPersonCalls{};
    mutable int                                compatPublishes{};

    std::optional<keyframe::CameraRenderState> currentViewpoint;
    std::optional<keyframe::CameraRenderState> exportViewpoint;
    int                                        setViewpointCalls{};
    int                                        observerUpdates{};

    bool                                      beginTimelineResult{true};
    int                                       beginTimelineCalls{};
    int                                       lastTimelineTick{-1};
    bool                                      cutSeekResult{true};
    int                                       cutSeekCalls{};
    int                                       lastCutSeekTick{-1};
    bool                                      lastCutSeekForced{false};
    ports::ReplayExportTickState              prepareTickResult{ports::ReplayExportTickState::Ready};
    std::vector<ports::ReplayExportTickState> prepareTickSequence;
    int                                       prepareTickCalls{};
    int                                       lastPrepareTick{-1};
    bool                                      finishInitializationResult{true};
    int                                       finishInitializationCalls{};
    int                                       endTimelineCalls{};
    int                                       seekCalls{};
    int                                       lastSeekTick{-1};
};

} // namespace playback::testing::fakes

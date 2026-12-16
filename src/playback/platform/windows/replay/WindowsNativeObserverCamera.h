#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/integration/CompatClock.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/NativeReplayPorts.h"

#include "mc/world/level/ChunkPos.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>

namespace playback::platform::windows::replay {

struct WindowsReplayContext;

class WindowsNativeObserverCamera final : public ports::INativeObserverCamera {
public:
    explicit WindowsNativeObserverCamera(WindowsReplayContext& context, std::function<void()> tickWeatherCallback = {});
    ~WindowsNativeObserverCamera() override {
        mServerSyncState->invalidated.store(true, std::memory_order_release);
        mServerSyncState->generation.fetch_add(1, std::memory_order_acq_rel);
        clearBlockPickState();
    }

    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;
    void                      pinCameraForRender(keyframe::CameraRenderState const& pose) override;
    void                      setObserverPose(keyframe::CameraRenderState const& pose) override;
    void                      parkObserverAtPose(keyframe::CameraRenderState const& pose) override;
    void                      teleportReplayPlayer(keyframe::CameraRenderState const& pose) override;
    [[nodiscard]] Perspective perspective() const override;
    void                      setPerspective(Perspective perspective) override;
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const override;
    void setSolidSky(bool enabled, uint32_t color) override;
    void setHideParticles(bool hidden) override;
    void setCameraRoll(float degrees) override;
    void publishCompatSnapshot(integration::CompatSessionSnapshot const& snapshot) const override;
    void applyLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) override;
    void onPlaybackSpeedChanged(float speed) override;
    void onExportCompatCameraChanged(
        state::editing::model::CameraKeyframeMode mode,
        std::optional<std::string_view>           subject
    ) override;
    void tickWeatherRendererIfNeeded() override;

    void               syncObserverServerPosition(keyframe::CameraRenderState const& pose) override;
    void               invalidateObserverServerSync() noexcept override;
    [[nodiscard]] bool hasPendingObserverServerSync() const noexcept override;
    [[nodiscard]] bool isFollowViewActive() const noexcept;
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
         pinFollowObserverForRender(std::optional<core::replay::ReplaySampleTime> sampleTime = std::nullopt);
    void updateObserverPreview();
    void resetForSessionEnd();

    [[nodiscard]] std::optional<std::array<int, 3>> pickBlock(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) const override;
    [[nodiscard]] uint64_t requestBlockPick(
        std::array<float, 3> const& origin,
        std::array<float, 3> const& direction,
        float                       maxDistance
    ) override;
    [[nodiscard]] ports::BlockPickResult pollBlockPick(uint64_t token) const override;
    [[nodiscard]] ports::BlockPickResult pollBlockPickPort(uint64_t requestId) const;
    void                                 processPendingBlockPicks();

private:
    // Camera, rendering and effects. BlockSource access for both clipping and picking is client-thread only.
    [[nodiscard]] bool isOnClientThread() const noexcept;

    WindowsReplayContext&                             mContext;
    std::function<void()>                             mTickWeatherCallback;
    std::atomic<std::thread::id>                      mClientThreadId{};
    float                                             mPlaybackSpeed{1.0f};
    mutable std::mutex                                mCompatShotMutex;
    std::optional<integration::CompatTrackCameraShot> mExportCompatShot;

    // Server sync and hook bridge. Follow and orbit poses come from CoreObserverRenderState via mContext.
    // Executor tasks capture the shared state and copied SDK values, never this or a borrowed context.
    struct AsyncServerSyncState {
        std::atomic<uint64_t> pendingCount{0};
        std::atomic<uint64_t> generation{0};
        std::atomic<bool>     invalidated{false};
    };

    std::shared_ptr<AsyncServerSyncState> const mServerSyncState{std::make_shared<AsyncServerSyncState>()};
    std::optional<ChunkPos>                     mLastObserverServerSyncChunk;
    bool                                        mObserverServerPositionDirty{false};

    // Block picker. Keep tokens monotonic across resets and discard results from an earlier session.
    struct PendingBlockPickRequest {
        uint64_t             token{};
        std::array<float, 3> origin{};
        std::array<float, 3> direction{};
        float                maxDistance{};
    };
    struct CompletedBlockPick {
        uint64_t                          token{};
        std::optional<std::array<int, 3>> block;
    };

    void clearBlockPickState() noexcept {
        std::scoped_lock lock(mBlockPickMutex);
        ++mBlockPickGeneration;
        mPendingBlockPick.reset();
        mCompletedBlockPick.reset();
    }

    mutable std::mutex                     mBlockPickMutex;
    uint64_t                               mBlockPickGeneration{0};
    uint64_t                               mNextBlockPickToken{1};
    std::optional<PendingBlockPickRequest> mPendingBlockPick;
    std::optional<CompletedBlockPick>      mCompletedBlockPick;
};

} // namespace playback::platform::windows::replay

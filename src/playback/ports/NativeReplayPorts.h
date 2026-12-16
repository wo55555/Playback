#pragma once

#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/TerrainChunkInjectionPlan.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/IWorldPicker.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::integration {
struct CompatSessionSnapshot;
}

namespace playback::ports {

struct NativeWorldLaunchState {
    bool joined{false};
    bool networkReady{false};
    bool failed{false};
    bool cleanupPending{false};
};

class INativeWorldLaunch {
public:
    using ConfigurationPackets = std::span<core::format::SerializedPacket const>;
    using SnapshotContexts     = std::span<core::format::PlaybackSnapshotContext const>;

    virtual ~INativeWorldLaunch() = default;
    [[nodiscard]] virtual bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) = 0;
    virtual void               leaveReplayWorld()                                                              = 0;
    virtual void               sweepOrphanWorldsIfIdle()                                                       = 0;
    [[nodiscard]] virtual bool mountReplayResourcePacks(
        std::filesystem::path const& replayFile,
        ConfigurationPackets         packets,
        std::string*                 error
    )                                                                                                           = 0;
    [[nodiscard]] virtual bool disableReplayResourcePacks(std::string* error)                                   = 0;
    [[nodiscard]] virtual bool prepareStartGame(ConfigurationPackets packets, std::string* error)               = 0;
    [[nodiscard]] virtual bool prepareRecordedBlockRegistry(ConfigurationPackets packets, std::string* error)   = 0;
    [[nodiscard]] virtual bool prepareRecordedItemRegistry(ConfigurationPackets packets, std::string* error)    = 0;
    virtual void prepareCustomDimensions(ConfigurationPackets configPackets, SnapshotContexts snapshotContexts) = 0;
    [[nodiscard]] virtual bool
    schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error) = 0;
    [[nodiscard]] virtual bool hasPendingReload() const noexcept                                      = 0;

    [[nodiscard]] virtual NativeWorldLaunchState observeWorldLaunchState() const noexcept = 0;
    virtual void                                 cancelPendingWorldLaunch()               = 0;
    virtual void                                 tickWorldLaunch()                        = 0;
};

class INativeChunkInjection {
public:
    enum class ApplyResult : uint8_t { Applied, TargetBusy, Failed };

    struct CompletionReceipt {
        int32_t                      dimensionId{};
        core::replay::ChunkColumnKey column{};
        bool                         succeeded{};
    };

    virtual ~INativeChunkInjection() = default;
    [[nodiscard]] virtual core::replay::LevelChunkPlanMeta
    decodeLevelChunkMeta(int index, std::string_view payload) const = 0;
    [[nodiscard]] virtual core::replay::SubChunkPlanMeta
                                      decodeSubChunkMeta(int index, std::string_view payload) const          = 0;
    [[nodiscard]] virtual ApplyResult applyRequestModeLevelChunkDirect(std::string_view payload)             = 0;
    [[nodiscard]] virtual ApplyResult applySubChunkDirect(std::string_view payload)                          = 0;
    [[nodiscard]] virtual bool        retainChunk(int32_t dimensionId, core::replay::ChunkColumnKey column)  = 0;
    virtual void                      releaseChunk(int32_t dimensionId, core::replay::ChunkColumnKey column) = 0;
    virtual void                      releaseRetainedChunks()                                                = 0;
    virtual void                      setNativeChunkSuppression(bool enabled)                                = 0;
    [[nodiscard]] virtual InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point> deadline, bool isExportSeek) = 0;
    [[nodiscard]] virtual bool                           isReplaySettled() const                            = 0;
    [[nodiscard]] virtual std::vector<CompletionReceipt> takeCompletionReceipts()                           = 0;

    virtual void               resetForSnapshot()                         = 0;
    virtual void               clearPendingInjectionQueues()              = 0;
    [[nodiscard]] virtual bool flushSeekLandingChunks()                   = 0;
    [[nodiscard]] virtual bool chunkInjectionHoldsReplay() const noexcept = 0;
};

class INativeEntityView {
public:
    // Destruction restores the actors' pre-render poses.
    struct RenderPoseScope {
        virtual ~RenderPoseScope() = default;
    };

    virtual ~INativeEntityView()                                                     = default;
    [[nodiscard]] virtual std::vector<ReplayEntityInfo> nativeReplayEntities() const = 0;
    [[nodiscard]] virtual std::vector<ReplayPlayerInfo> nativeReplayPlayers() const  = 0;
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const& time, int64_t actorId) const = 0;
    [[nodiscard]] virtual std::unique_ptr<RenderPoseScope>
                               createReplayEntityRenderScope(core::replay::ReplaySampleTime const& sample)          = 0;
    virtual void               applyEntityMoves(std::span<core::format::EntityMoveSample const> moves)              = 0;
    virtual void               applyLocalViewSamples(std::span<ReplayLocalViewSample const> samples)                = 0;
    virtual void               holdItemUseBetweenTicks()                                                            = 0;
    virtual void               beforePreviewTickAdvance(int nextTick)                                               = 0;
    virtual void               updateEntityComponents(int64_t actorId, uint16_t packetId, std::string_view payload) = 0;
    virtual void               applyObserverSkin(int64_t playerId)                                                  = 0;
    virtual void               restoreObserverSkin()                                                                = 0;
    virtual void               syncFollowedPlayerHud(int64_t playerId)                                              = 0;
    virtual void               restoreFollowedPlayerHud()                                                           = 0;
    virtual void               syncFollowedPlayerHotbar(int64_t playerId)                                           = 0;
    virtual void               setEntityVisibility(core::replay::EntityVisibilityState const& state)                = 0;
    virtual void               clearEntityVisibility()                                                              = 0;
    virtual void               setSubjectHidden(int64_t actorId, bool hidden)                                       = 0;
    [[nodiscard]] virtual bool clearRecordedEntities(std::span<int64_t const> actorIds)                             = 0;
    [[nodiscard]] virtual bool clearReplayObjectives(std::span<std::string const> objectives)                       = 0;
};

class INativeObserverCamera : public IWorldPicker {
public:
    enum class Perspective : uint8_t { FirstPerson, ThirdPersonBack, ThirdPersonFront };

    ~INativeObserverCamera() override                                                                     = default;
    [[nodiscard]] virtual std::optional<CapturedCameraPose> captureClientCamera() const                   = 0;
    virtual void                      pinCameraForRender(keyframe::CameraRenderState const& pose)         = 0;
    virtual void                      setObserverPose(keyframe::CameraRenderState const& pose)            = 0;
    virtual void                      parkObserverAtPose(keyframe::CameraRenderState const& pose)         = 0;
    virtual void                      teleportReplayPlayer(keyframe::CameraRenderState const& pose)       = 0;
    virtual void                      syncObserverServerPosition(keyframe::CameraRenderState const& pose) = 0;
    virtual void                      invalidateObserverServerSync() noexcept                             = 0;
    [[nodiscard]] virtual bool        hasPendingObserverServerSync() const noexcept                       = 0;
    [[nodiscard]] virtual Perspective perspective() const                                                 = 0;
    virtual void                      setPerspective(Perspective perspective)                             = 0;
    [[nodiscard]] virtual state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const = 0;
    virtual void setSolidSky(bool enabled, uint32_t color)                                                    = 0;
    virtual void setHideParticles(bool hidden)                                                                = 0;
    virtual void setCameraRoll(float degrees)                                                                 = 0;
    virtual void publishCompatSnapshot(integration::CompatSessionSnapshot const& snapshot) const              = 0;

    virtual void applyLocalCameraOffset(ReplayCameraOffsetEvent const& event) = 0;
    virtual void onPlaybackSpeedChanged(float speed)                          = 0;
    virtual void onExportCompatCameraChanged(
        state::editing::model::CameraKeyframeMode mode,
        std::optional<std::string_view>           subject
    )                                          = 0;
    virtual void tickWeatherRendererIfNeeded() = 0;
};

struct NativeReplayPorts {
    INativeWorldLaunch*    worldLaunch{nullptr};
    INativeChunkInjection* chunkInjection{nullptr};
    INativeEntityView*     entityView{nullptr};
    INativeObserverCamera* observerCamera{nullptr};
};

} // namespace playback::ports

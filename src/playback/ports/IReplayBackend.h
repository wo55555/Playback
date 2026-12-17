#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/CameraKeyframe.h"
#include "playback/state/editing/models/MathTypes.h"
#include "playback/state/editing/models/SceneVisibility.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::ports {

struct ReplayBackendCapabilities {
    bool supportsLiveWorld{false};
    bool supportsSeekFreeze{false};
    bool supportsDimensionChange{false};
    bool supportsPersistentChunks{false};
    bool supportsResourcePacks{false};
    bool supportsMemoryAudio{false};
    bool supportsModData{false};
    bool supportsScreenPreview{false};
    bool supportsBlockRaycast{false};
    bool supportsAsyncWorldReload{false};
    bool usesClientTickLoop{false};
    bool supportsCameraRoll{false};
    bool supportsHideParticles{false};
    bool supportsSolidSky{false};
    // The editor free camera supplies the viewpoint even while the live actor is parked after a scrub.
    bool usesFreeCameraViewpoint{false};
};

struct ReplayCameraOffsetEvent {
    float offsetX{};
    float offsetY{};
    float offsetZ{};
    float fov{70.0f};
    bool  hasView{false};
    float viewX{};
    float viewY{};
    float viewZ{};
    float viewYaw{};
    float viewPitch{};
};

struct ReplayLocalViewSample {
    float fraction{};
    float pitch{};
    float yaw{};
};

struct AudioListenerSample {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    bool  valid{false};
    bool  followingRecorder{false};
};

struct ReplayMemorySoundEvent {
    std::string                 soundName;
    uint64_t                    contentHash{};
    bool                        is3D{false};
    float                       minDistance{};
    float                       maxDistance{};
    float                       volume{1.0f};
    float                       pitch{1.0f};
    bool                        useLegacyMaxDistance{false};
    bool                        isTTS{false};
    std::vector<uint8_t> const* blob{nullptr};
};

struct ReplayModRecordEvent {
    std::string          channelName;
    uint32_t             kind{};
    uint32_t             version{};
    int64_t              tick{0};
    int64_t              actorRuntimeId{};
    bool                 isLocalPlayer{false};
    bool                 isBaseline{false};
    std::vector<uint8_t> payload;
    bool                 catchUp{false};
};

struct ReplayWorldState {
    bool        active{false};
    bool        joined{false};
    bool        ready{false};
    bool        transitioning{false};
    bool        dimensionTransitionPending{false};
    std::string statusBanner;
    bool        networkReady{true};
    bool        failed{false};
    bool        readerBoundaryPending{false};
};

enum class SnapshotPrepareResult : uint8_t { Ready, Deferred, Failed };

enum class InjectionDrainStatus : uint8_t {
    Idle,
    Completed,
    CompletedYieldOneTick,
    StreamingContinue,
    HoldsReplay,
    Failed
};

enum class MutationGateStatus : uint8_t { Ready, Wait, Failed };

struct ReplayArchiveContext {
    std::filesystem::path                              filePath;
    core::format::PlaybackMeta                         meta{};
    core::format::ReplayCompatibilityReport            compatibilityReport{};
    bool                                               usingPersistentChunks{false};
    std::vector<core::format::PlaybackSnapshotContext> snapshotContexts;
    std::vector<core::format::SerializedPacket>        initialConfigPackets;
    bool                                               hasServerResourcePacks{false};
};

// SDK-agnostic backend port bridging platform-independent replay playback to a world/render runtime.
class IReplayBackend {
public:
    virtual ~IReplayBackend() = default;

    [[nodiscard]] virtual ReplayBackendCapabilities capabilities() const noexcept             = 0;
    virtual void                                    setUsingPersistentChunks(bool enabled)    = 0;
    [[nodiscard]] virtual ServerResourcePackStatus  serverResourcePackStatus() const noexcept = 0;

    // Runtime controls
    virtual void                                           resetWorldLifecycle()                              = 0;
    virtual void                                           setPacketCaptureEnabled(bool enabled)              = 0;
    [[nodiscard]] virtual LivePose                         readLivePose() const                               = 0;
    [[nodiscard]] virtual std::vector<WorldEntitySnapshot> queryWorldEntities() const                         = 0;
    [[nodiscard]] virtual uint64_t                         entityBindingRevision() const                      = 0;
    virtual void                                           setAudioListenerSample(AudioListenerSample const&) = 0;
    virtual void                                           setSimulationPaused(bool paused)                   = 0;
    virtual void                                           setSimulationTimeScale(float scale)                = 0;
    virtual void                                           clearCameraOverride()                              = 0;
    virtual void                                           setThirdPerson(bool enabled)                       = 0;
    virtual void                                           setHudHidden(bool hidden)                          = 0;

    // World lifecycle & dimensions
    [[nodiscard]] virtual bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) = 0;
    virtual void               leaveReplayWorld()                                                              = 0;
    virtual void               tickWorldLifecycle(float dtSeconds)                                             = 0;
    [[nodiscard]] virtual ReplayWorldState worldState() const                                                  = 0;
    virtual void                           sweepOrphanWorldsIfIdle()                                           = 0;

    // Snapshot, packet, chunk & persistent dispatch
    virtual void beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) = 0;
    virtual void endSnapshot(int32_t chunkIndex)                                                     = 0;
    virtual void applyConfigurationPacket(uint16_t packetId, std::string_view payload)               = 0;
    virtual void applyGamePacket(uint16_t packetId, std::string_view payload)                        = 0;
    virtual void applyLocalPlayerPayload(std::string_view payload)                                   = 0;
    virtual void applyEntityMoves(std::span<core::format::EntityMoveSample const> moves)             = 0;
    virtual void applyPersistentChunk(std::string_view payload)                                      = 0;
    virtual void applyPersistentBlockUpdate(core::format::PersistentBlockUpdateEntry const& entry)   = 0;
    virtual void applyPersistentItemUpdate(core::format::PersistentItemUpdateEntry const& entry)     = 0;
    virtual void onTickAdvanced(int32_t currentTick, bool bulkSeek)                                  = 0;
    virtual void setBulkSeekMode(bool active)                                                        = 0;
    virtual void clearPendingDispatches()                                                            = 0;

    // Camera, audio, mod data, environment, visibility & queries
    virtual void onLocalCameraOffset(ReplayCameraOffsetEvent const& event)              = 0;
    virtual void onLocalViewSamples(std::span<ReplayLocalViewSample const> samples)     = 0;
    virtual void onMemorySound(ReplayMemorySoundEvent const& event)                     = 0;
    virtual void onModData(ReplayModRecordEvent const& event)                           = 0;
    virtual void setObserverPose(keyframe::CameraRenderState const& pose)               = 0;
    [[nodiscard]] virtual std::optional<CapturedCameraPose> captureClientCamera() const = 0;
    [[nodiscard]] virtual state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const = 0;
    virtual void setTimeOfDayOverride(std::optional<double> ticks)                                            = 0;
    virtual void setWeatherOverride(core::replay::ReplayWeatherMode mode)                                     = 0;
    virtual void setSolidSky(bool enabled, uint32_t color)                                                    = 0;
    virtual void
    applyEntityVisibility(state::editing::model::SceneVisibility const& visibility, uint64_t subjectGeneration) = 0;
    virtual void clearEntityVisibility()                                                                        = 0;
    // Forgets the last visibility push so the next apply resolves and pushes again.
    virtual void invalidateEntityVisibility() noexcept                                 = 0;
    virtual void setFollowingRecorder(bool /*following*/, bool /*firstPerson*/ = true) = 0;
    virtual void syncPreviewAfterSeek()                                                = 0;

    // True once pending packet and sub-chunk injections have drained. Export waits on this before the next tick.
    virtual bool isReplaySettled() const = 0;
    // Places the observer at the upcoming tick's camera before that tick's packets are applied.
    virtual void moveExportObserver(keyframe::CameraRenderState const& pose) = 0;
    // Notifies the backend that an export timeline is driving playback, so it can freeze or resume the world.
    virtual void onExportTimeline(bool active) = 0;

    // Archive, reload, compatibility & snapshot preparation
    [[nodiscard]] virtual bool onArchiveOpened(ReplayArchiveContext const& context, std::string* error = nullptr) = 0;
    [[nodiscard]] virtual bool hasPendingReload() const noexcept                                                  = 0;
    [[nodiscard]] virtual bool
    schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error = nullptr) = 0;
    [[nodiscard]] virtual bool
                 reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error = nullptr) = 0;
    virtual void mergeCompatibilityStats(core::format::ReplayCompatibilityReport& report) const                   = 0;
    virtual void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt)                  = 0;
    virtual void publishCompatSnapshot() const                                                                    = 0;
    [[nodiscard]] virtual SnapshotPrepareResult
                 prepareSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) = 0;
    virtual void applyPersistentBlockUpdates(core::format::PersistentBlockUpdates const& batch)        = 0;
    [[nodiscard]] virtual bool shouldInterruptCurrentTick() const noexcept                             = 0;
    [[nodiscard]] virtual bool shouldDispatchMemorySounds() const noexcept                             = 0;
    virtual void               onPausedChanged(bool paused)                                            = 0;
    virtual void               onPlaybackSpeedChanged(float speed)                                     = 0;
    virtual void               onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot)    = 0;
    virtual void               onSeekFinished(int landedTick, bool resumeAfterSeek)                    = 0;
    virtual void               onExportInitFinished()                                                  = 0;
    virtual void               onExportCompatCameraChanged(
                      state::editing::model::CameraKeyframeMode mode,
                      std::optional<std::string_view>           subject
                  ) = 0;

    // Client-tick loop & async injection
    [[nodiscard]] virtual bool beginClientTick()               = 0;
    virtual void               endClientTick(bool freezeLevel) = 0;
    virtual void               onWorldReady()                  = 0;
    [[nodiscard]] virtual InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point> deadline, bool isExportSeek) = 0;
    [[nodiscard]] virtual bool chunkInjectionHoldsReplay() const noexcept                                   = 0;
    virtual void               holdItemUseBetweenTicks()                                                    = 0;
    virtual void               beforePreviewTickAdvance(int nextTick)                                       = 0;
    virtual void               afterReplayTickAdvanced(bool bulkCatchUp)                                    = 0;

    // Mutation gate, seek window & failure
    [[nodiscard]] virtual bool isWaitingForScreenClose() const noexcept = 0;
    [[nodiscard]] virtual bool isSeekDrainPending() const noexcept      = 0;
    // Abandon the seek target without discarding outstanding world writes.
    virtual void                             cancelSeekDrain() noexcept {}
    [[nodiscard]] virtual MutationGateStatus prepareMutationForSnapshot()                                  = 0;
    [[nodiscard]] virtual MutationGateStatus prepareMutationForSeek(int targetTick, bool fastForward)      = 0;
    [[nodiscard]] virtual bool canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const  = 0;
    virtual void               onSeekRedirectedInPlace(int newTargetTick, bool duringChunkInjection)       = 0;
    [[nodiscard]] virtual bool onSeekWindowEntered(int currentTick, int targetTick, bool exportSeek)       = 0;
    virtual void beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) = 0;
    [[nodiscard]] virtual bool flushSeekLandingChunks()                                                    = 0;
    virtual void               onSessionFailure(std::string_view reason)                                   = 0;
};

} // namespace playback::ports

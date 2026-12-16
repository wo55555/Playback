#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/ReplaySampleTime.h"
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
    bool ownsNativeObserverCamera{false};
    bool ownsNativeEntityRoster{false};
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

    // Runtime controls with temporary defaults until the G2 cutover.
    virtual void                   setTargetGameVersion(std::string_view version) { (void)version; }
    virtual void                   resetWorldLifecycle() {}
    virtual void                   setPacketCaptureEnabled(bool enabled) { (void)enabled; }
    [[nodiscard]] virtual LivePose readLivePose() const { return {}; }
    [[nodiscard]] virtual std::vector<WorldEntitySnapshot> queryWorldEntities() const { return {}; }
    [[nodiscard]] virtual uint64_t                         entityBindingRevision() const { return 0; }
    virtual void                                           setAudioListenerSample(AudioListenerSample const&) {}
    virtual void                                           setSimulationPaused(bool paused) { (void)paused; }
    virtual void                                           setSimulationTimeScale(float scale) { (void)scale; }
    virtual void                                           clearCameraOverride() {}
    virtual void                                           setThirdPerson(bool enabled) { (void)enabled; }
    virtual void                                           setHudHidden(bool hidden) { (void)hidden; }

    // World lifecycle & dimensions
    [[nodiscard]] virtual bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) = 0;
    virtual void               leaveReplayWorld()                                                              = 0;
    virtual void               tickWorldLifecycle(float dtSeconds) { (void)dtSeconds; }
    [[nodiscard]] virtual ReplayWorldState worldState() const = 0;
    virtual void                           sweepOrphanWorldsIfIdle() {}
    virtual void                           beginDimensionChange(int32_t dimensionId) { (void)dimensionId; }

    // Snapshot, packet, chunk & persistent dispatch
    virtual void beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
        (void)chunkIndex;
        (void)ctx;
    }
    virtual void endSnapshot(int32_t chunkIndex) { (void)chunkIndex; }
    virtual void applyConfigurationPacket(uint16_t packetId, std::string_view payload) = 0;
    virtual void applyGamePacket(uint16_t packetId, std::string_view payload)          = 0;
    virtual void applyLocalPlayerPayload(std::string_view payload) { (void)payload; }
    virtual void applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) { (void)moves; }
    virtual void applyPersistentChunk(std::string_view payload) { (void)payload; }
    virtual void applyPersistentBlockUpdate(core::format::PersistentBlockUpdateEntry const& entry) { (void)entry; }
    virtual void applyPersistentItemUpdate(core::format::PersistentItemUpdateEntry const& entry) { (void)entry; }
    virtual void onTickAdvanced(int32_t currentTick, bool bulkSeek) {
        (void)currentTick;
        (void)bulkSeek;
    }
    virtual void setBulkSeekMode(bool active) { (void)active; }
    virtual void clearPendingDispatches() {}

    // Camera, audio, mod data, environment, visibility & queries
    virtual void onLocalCameraOffset(ReplayCameraOffsetEvent const& event) { (void)event; }
    virtual void onLocalViewSamples(std::span<ReplayLocalViewSample const> samples) { (void)samples; }
    virtual void onMemorySound(ReplayMemorySoundEvent const& event) { (void)event; }
    virtual void onModData(ReplayModRecordEvent const& event) { (void)event; }
    virtual void setObserverPose(keyframe::CameraRenderState const& pose) { (void)pose; }
    [[nodiscard]] virtual std::optional<CapturedCameraPose> captureClientCamera() const { return std::nullopt; }
    [[nodiscard]] virtual state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const {
        (void)anchor;
        return target;
    }
    virtual void setTimeOfDayOverride(std::optional<double> ticks) { (void)ticks; }
    virtual void setWeatherOverride(core::replay::ReplayWeatherMode mode) { (void)mode; }
    virtual void setSolidSky(bool enabled, uint32_t color) {
        (void)enabled;
        (void)color;
    }
    virtual void
    applyEntityVisibility(state::editing::model::SceneVisibility const& visibility, uint64_t subjectGeneration) {
        (void)visibility;
        (void)subjectGeneration;
    }
    virtual void clearEntityVisibility() {}
    // Forgets the last visibility push so the next apply resolves and pushes again.
    virtual void invalidateEntityVisibility() noexcept {}
    virtual void setFollowingRecorder(bool /*following*/, bool /*firstPerson*/ = true) {}
    virtual void syncPreviewAfterSeek() {}

    // True once pending packet and sub-chunk injections have drained. Export waits on this before the next tick.
    virtual bool isReplaySettled() const { return true; }
    // Places the observer at the upcoming tick's camera before that tick's packets are applied.
    virtual void moveExportObserver(keyframe::CameraRenderState const& pose) { setObserverPose(pose); }
    // Notifies the backend that an export timeline is driving playback, so it can freeze or resume the world.
    virtual void onExportTimeline(bool active) { (void)active; }

    // Archive, reload, compatibility & snapshot preparation
    [[nodiscard]] virtual bool onArchiveOpened(ReplayArchiveContext const& context, std::string* error = nullptr) {
        (void)context;
        (void)error;
        return true;
    }
    [[nodiscard]] virtual bool hasPendingReload() const noexcept { return false; }
    [[nodiscard]] virtual bool
    schedulePendingReload(std::filesystem::path const& filePath, int restoreTick, std::string* error = nullptr) {
        (void)filePath;
        (void)restoreTick;
        (void)error;
        return true;
    }
    [[nodiscard]] virtual bool
    reloadReplayResourcePacks(std::filesystem::path const& replayFile, std::string* error = nullptr) {
        (void)replayFile;
        (void)error;
        return true;
    }
    virtual void mergeCompatibilityStats(core::format::ReplayCompatibilityReport& report) const { (void)report; }
    virtual void enforceReplayWorldTime(std::optional<float> partialTickOverride = std::nullopt) {
        (void)partialTickOverride;
    }
    virtual void publishCompatSnapshot() const {}
    [[nodiscard]] virtual SnapshotPrepareResult
    prepareSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
        (void)chunkIndex;
        (void)ctx;
        return SnapshotPrepareResult::Ready;
    }
    virtual void applyPersistentBlockUpdates(core::format::PersistentBlockUpdates const& batch) {
        for (auto const& entry : batch.entries) {
            applyPersistentBlockUpdate(entry);
        }
    }
    [[nodiscard]] virtual bool shouldInterruptCurrentTick() const noexcept { return false; }
    [[nodiscard]] virtual bool shouldDispatchMemorySounds() const noexcept { return true; }
    virtual void               onPausedChanged(bool paused) { (void)paused; }
    virtual void               onPlaybackSpeedChanged(float speed) { (void)speed; }
    virtual void               onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) {
        (void)targetTick;
        (void)exportSeek;
        (void)forceSnapshot;
    }
    virtual void onSeekFinished(int landedTick, bool resumeAfterSeek) {
        (void)landedTick;
        (void)resumeAfterSeek;
    }
    virtual void onExportInitFinished() {}
    virtual void onExportCompatCameraChanged(
        state::editing::model::CameraKeyframeMode mode,
        std::optional<std::string_view>           subject
    ) {
        (void)mode;
        (void)subject;
    }

    // Client-tick loop & async injection
    [[nodiscard]] virtual bool beginClientTick() { return true; }
    virtual void               endClientTick(bool freezeLevel) { (void)freezeLevel; }
    virtual void               onWorldReady() {}
    [[nodiscard]] virtual InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point> deadline, bool isExportSeek) {
        (void)deadline;
        (void)isExportSeek;
        return InjectionDrainStatus::Idle;
    }
    [[nodiscard]] virtual bool chunkInjectionHoldsReplay() const noexcept { return false; }
    virtual void               holdItemUseBetweenTicks() {}
    virtual void               beforePreviewTickAdvance(int nextTick) { (void)nextTick; }
    virtual void               afterReplayTickAdvanced(bool bulkCatchUp) { (void)bulkCatchUp; }

    // Mutation gate, seek window & failure
    [[nodiscard]] virtual bool               isWaitingForScreenClose() const noexcept { return false; }
    [[nodiscard]] virtual bool               isSeekDrainPending() const noexcept { return false; }
    [[nodiscard]] virtual MutationGateStatus prepareMutationForSnapshot() { return MutationGateStatus::Ready; }
    [[nodiscard]] virtual MutationGateStatus prepareMutationForSeek(int targetTick, bool fastForward) {
        (void)targetTick;
        (void)fastForward;
        return MutationGateStatus::Ready;
    }
    [[nodiscard]] virtual bool canRedirectSeekInPlace(int newTargetTick, bool duringChunkInjection) const {
        (void)newTargetTick;
        (void)duringChunkInjection;
        return false;
    }
    virtual void onSeekRedirectedInPlace(int newTargetTick, bool duringChunkInjection) {
        (void)newTargetTick;
        (void)duringChunkInjection;
    }
    [[nodiscard]] virtual bool onSeekWindowEntered(int currentTick, int targetTick, bool exportSeek) {
        (void)currentTick;
        (void)targetTick;
        (void)exportSeek;
        return false;
    }
    virtual void beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) {
        (void)currentTick;
        (void)targetTick;
        (void)exportSeek;
        (void)bulkCatchUp;
    }
    [[nodiscard]] virtual bool flushSeekLandingChunks() { return true; }
    virtual void               onSessionFailure(std::string_view reason) { (void)reason; }

    // Optional native observer camera & live roster overrides (consulted when capability flags are true)
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState>
    sampleNativeEntityAnchor(core::replay::ReplaySampleTime const& time, std::string_view choice) const {
        (void)time;
        (void)choice;
        return std::nullopt;
    }
    [[nodiscard]] virtual std::optional<int64_t> resolveNativeSubjectRawId(std::string_view choice) const {
        (void)choice;
        return std::nullopt;
    }
    [[nodiscard]] virtual std::vector<ReplayPlayerInfo> nativeReplayPlayers() const { return {}; }
    [[nodiscard]] virtual std::vector<ReplayEntityInfo> nativeReplayEntities() const { return {}; }
    [[nodiscard]] virtual OrbitCameraSnapshot           nativeThirdPersonOrbitSnapshot() const { return {}; }
    [[nodiscard]] virtual std::string                   nativeUserSubjectChoice() const { return {}; }
    virtual void                                        setNativeSubjectChoice(std::string choice) { (void)choice; }
    virtual void               setNativeShotSubject(std::optional<std::string> subject) { (void)subject; }
    [[nodiscard]] virtual bool isNativeFollowingRecordedPlayer() const noexcept { return false; }
    virtual void               setNativeFollowRecordedPlayer(bool follow) { (void)follow; }
    [[nodiscard]] virtual bool isNativeFollowThirdPerson() const noexcept { return false; }
    virtual void               setNativeFollowThirdPerson(bool thirdPerson) { (void)thirdPerson; }
    virtual void               adjustNativeThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
        (void)deltaYaw;
        (void)deltaPitch;
        (void)deltaDistance;
    }
    virtual void adjustNativeFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) {
        (void)forward;
        (void)right;
        (void)up;
        (void)deltaYaw;
        (void)deltaPitch;
    }
    virtual void resetNativeThirdPersonOrbit() {}
    virtual void requestNativeParkObserver(keyframe::CameraRenderState const& pose) { (void)pose; }
    virtual void requestNativeTeleportToRecordedPlayer() {}
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState> nativeCurrentCameraViewpoint() const noexcept {
        return std::nullopt;
    }
};

} // namespace playback::ports

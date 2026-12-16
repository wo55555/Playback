#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::ports {

struct PersistentBlockApplyResult {
    uint32_t applied{0};
    uint32_t filtered{0};
    uint32_t deferred{0};
    uint32_t dropped{0};
};

// Shared by copies of a queued game-thread task. The last copy also completes a discarded task.
class GameThreadOnceGuard {
public:
    explicit GameThreadOnceGuard(std::function<void()> onDone) : mOnDone(std::move(onDone)) {}
    ~GameThreadOnceGuard() { finish(); }

    void finish() {
        if (!mDone.exchange(true, std::memory_order_acq_rel)) mOnDone();
    }

private:
    std::atomic<bool>     mDone{false};
    std::function<void()> mOnDone;
};

struct RuntimeVec3 {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
};

struct LivePose {
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
    bool  valid{false};
    bool  hasPosition{false};
    bool  hasRotation{false};
    bool  hasFov{false};
    bool  hasGrounded{false};
    bool  onGround{true};

    [[nodiscard]] bool hasExplicitComponentFlags() const noexcept {
        return hasPosition || hasRotation || hasFov || hasGrounded;
    }
    [[nodiscard]] bool positionValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasPosition : valid) && std::isfinite(x) && std::isfinite(y)
            && std::isfinite(z);
    }
    [[nodiscard]] bool rotationValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasRotation : valid) && std::isfinite(yaw) && std::isfinite(pitch);
    }
    [[nodiscard]] bool fovValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasFov : valid) && std::isfinite(fov) && fov > 1.0f && fov < 179.0f;
    }
    [[nodiscard]] bool groundedValid() const noexcept { return hasGrounded; }
    [[nodiscard]] bool isComplete() const noexcept { return positionValid() && rotationValid(); }
};

struct ActiveWorldIdentity {
    uint64_t    worldSessionId{0};
    std::string levelId;
    std::string worldName;
    bool        isRemoteServer{false};
};

// Queued writes must copy this guard and validate it against the live world before applying.
struct WorldWriteGuard {
    uint64_t    worldGeneration{0};
    uint64_t    expectedWorldSessionId{0};
    std::string expectedLevelId;
    std::string expectedWorldName;
};

struct LocalIdentitySnapshot {
    uint64_t                               worldSessionId{0};
    std::optional<int64_t>                 uniqueId;
    std::optional<uint64_t>                runtimeId;
    std::optional<std::array<uint8_t, 16>> uuid;
    std::string                            name;
    bool                                   playerAvailable{false};

    [[nodiscard]] bool hasAnyIdentity() const noexcept { return uniqueId || runtimeId || uuid; }
    [[nodiscard]] bool isValid() const noexcept { return worldSessionId != 0 && playerAvailable && hasAnyIdentity(); }
};

struct ObservedInboundPacket {
    uint16_t                packetId{0};
    std::string             payload;
    std::optional<uint32_t> serializationMode;
};

struct DimensionCancelToken {
    std::shared_ptr<std::atomic<bool>> state;

    [[nodiscard]] bool isCancelled() const noexcept { return state && state->load(std::memory_order_acquire); }
};

struct DimensionTeleportRequest {
    uint64_t                generation{0};
    int32_t                 targetDimensionId{0};
    std::optional<LivePose> targetPose;
    bool                    relocateWithinDimension{false};
    DimensionCancelToken    cancellation;
};

enum class DimensionTeleportStatus : uint8_t { Succeeded, Failed, Cancelled };

struct DimensionTeleportResult {
    uint64_t                generation{0};
    DimensionTeleportStatus status{DimensionTeleportStatus::Failed};
};

struct DimensionTransitionSnapshot {
    int32_t                localDimensionId{-1};
    bool                   playerAvailable{false};
    bool                   clientAvailable{false};
    bool                   waitingForAck{false};
    bool                   loadingScreenVisible{false};
    bool                   readyToRender{false};
    std::optional<int32_t> dimensionMinHeight;
    std::optional<int32_t> dimensionMaxHeight;
    std::string            dimensionName;
};

class IDimensionRuntime {
public:
    using Completion = std::function<void(DimensionTeleportResult)>;

    virtual ~IDimensionRuntime() = default;

    virtual void requestDimensionTeleport(DimensionTeleportRequest request, Completion completion)     = 0;
    [[nodiscard]] virtual DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept = 0;
    [[nodiscard]] virtual bool                        sendDimensionChangeAck()                         = 0;
};

struct WorldEntitySnapshot {
    std::string choice;
    std::string label;
    uint8_t     filter{0};
    float       x{0.0f};
    float       y{0.0f};
    float       z{0.0f};
    float       height{1.8f};
    float       distance{0.0f};
    bool        recorder{false};
    bool        player{false};
    bool        mob{false};
};

struct RuntimeCapabilities {
    bool packetCapture{false};
    bool packetReplay{false};
    bool worldLaunch{false};
    bool nativeUi{false};
    bool resourcePacks{false};
    bool memoryAudio{false};
    bool seekFreeze{false};
    bool screenPreview{false};
    bool blockRaycast{false};
    bool persistentBlocks{false};
    bool persistentItems{false};
    bool cameraRoll{false};
    bool hideParticles{false};
    bool packetCodec{false};
    bool dimensionChange{false};
    bool solidSky{false};
    bool clientTick{false};
    bool nativeSpatialAudio{false};
    bool particleAging{false};
    bool packEmbedding{false};
    bool subjectHiding{false};
};

struct RuntimeMemorySoundRequest {
    std::string_view soundName;
    uint64_t         contentHash{};
    uint8_t const*   data{nullptr};
    std::size_t      size{};
    bool             is3D{false};
    float            minDistance{};
    float            maxDistance{};
    float            volume{1.0f};
    float            pitch{1.0f};
    bool             useLegacyMaxDistance{false};
    bool             isTTS{false};
};

// Narrow runtime port decoupling shared recording and replay engines in playback_core
// from platform-specific game engine hooks.
class IGameRuntime {
public:
    using InboundPacketObserver = std::function<void(ObservedInboundPacket packet)>;
    using LaunchWorldCallback   = std::function<void(bool ok, std::string error)>;
    using GameThreadTask        = std::function<void()>;

    virtual ~IGameRuntime() = default;

    [[nodiscard]] virtual IDimensionRuntime& dimensionRuntime() noexcept = 0;

    // Runtime capabilities
    [[nodiscard]] virtual RuntimeCapabilities capabilities() const noexcept = 0;

    // Live world and pose queries
    [[nodiscard]] virtual bool                             isInWorld() const noexcept        = 0;
    [[nodiscard]] virtual bool                             isInServer() const noexcept       = 0;
    [[nodiscard]] virtual bool                             isLeaveWorldDone() const noexcept = 0;
    [[nodiscard]] virtual uint64_t                         worldSessionId() const noexcept   = 0;
    [[nodiscard]] virtual LocalIdentitySnapshot            readLocalIdentity() const         = 0;
    [[nodiscard]] virtual std::filesystem::path            worldsRootPath() const            = 0;
    [[nodiscard]] virtual LivePose                         readLivePose() const              = 0;
    [[nodiscard]] virtual std::vector<WorldEntitySnapshot> queryWorldEntities() const        = 0;

    [[nodiscard]] virtual ActiveWorldIdentity activeWorldIdentity() const = 0;

    [[nodiscard]] virtual bool isOnGameThread() const noexcept = 0;
    [[nodiscard]] virtual std::optional<RuntimeVec3>
    clipCameraRay(RuntimeVec3 const& anchor, RuntimeVec3 const& target) const = 0;

    // Optional screen preview controls and world queries.
    [[nodiscard]] virtual std::string topScreenName() const                                 = 0;
    virtual bool                      popTopScreenIfExpected(std::string_view expected)     = 0;
    [[nodiscard]] virtual bool        setContainerKeepOpen(bool enabled)                    = 0;
    [[nodiscard]] virtual uint64_t    containerKeepOpenOverrides() const noexcept           = 0;
    [[nodiscard]] virtual bool        hasEntity(int64_t uniqueId) const                     = 0;
    [[nodiscard]] virtual bool        hasBlockEntity(int32_t x, int32_t y, int32_t z) const = 0;

    // Camera, simulation and HUD controls
    virtual void applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) = 0;
    virtual void clearCameraOverride()                                                             = 0;
    virtual void setThirdPerson(bool thirdPerson)                                                  = 0;
    virtual void setSimulationPaused(bool paused)                                                  = 0;
    virtual void setLevelSimPaused(bool paused)                                                    = 0;
    virtual void setSimulationTimeScale(float speed)                                               = 0;
    virtual void setHudHidden(bool hidden)                                                         = 0;

    // Replay world lifecycle
    virtual void
    launchWorldAsync(std::string levelId, core::replay::ReplayWorldSpec spec, LaunchWorldCallback onResult) = 0;
    virtual void requestLeaveWorldAsync()                                                                   = 0;
    virtual void deleteWorldAsync(std::string levelId, std::filesystem::path worldsRoot)                    = 0;
    virtual void cancelPendingWorldLaunch()                                                                 = 0;

    // Packet capture and replay streaming
    virtual void                   setInboundPacketObserver(InboundPacketObserver observer)                      = 0;
    virtual void                   setPacketCaptureEnabled(bool active)                                          = 0;
    virtual void                   setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) = 0;
    virtual void                   enqueueGameThread(GameThreadTask task)                                        = 0;
    [[nodiscard]] virtual bool     injectPacketOnGameThread(uint16_t packetId, std::string_view payload)         = 0;
    [[nodiscard]] virtual uint64_t subChunkRequestCount() const noexcept                                         = 0;
    [[nodiscard]] virtual std::vector<std::string> takePendingSubChunkRequests()                                 = 0;

    // Persistent replay updates.
    [[nodiscard]] virtual PersistentBlockApplyResult
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) = 0;
    [[nodiscard]] virtual bool
    applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry) = 0;

    // Apply level time and dimension weather on the game thread.
    virtual void applyWorldTime(int32_t ticks)                      = 0;
    virtual void pinWeather(float rain, float lightning, float fog) = 0;
    virtual void setDaylightCycleStopped(bool stopped)              = 0;

    using EnvApplyCallback = std::function<void(bool applied)>;
    virtual void applyWorldTimeAsync(int32_t ticks, EnvApplyCallback onComplete, WorldWriteGuard const& guard = {}) = 0;
    virtual void pinWeatherAsync(
        float                  rain,
        float                  lightning,
        float                  fog,
        EnvApplyCallback       onComplete,
        WorldWriteGuard const& guard = {}
    ) = 0;
    virtual void
    setDaylightCycleStoppedAsync(bool stopped, EnvApplyCallback onComplete, WorldWriteGuard const& guard = {}) = 0;

    // Publish recorded state and overrides to the replay environment hooks.
    virtual void setWorldEnvActive(bool active)                                                    = 0;
    virtual void publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) = 0;
    virtual void publishWorldTimeOverride(std::optional<double> ticks)                             = 0;
    virtual void publishWeatherOverride(core::replay::ReplayWeatherMode mode)                      = 0;

    // Replay visuals and export timeline
    virtual void setSolidSky(bool enabled, uint32_t color)                             = 0;
    virtual void setEntityVisibility(core::replay::EntityVisibilityState const& state) = 0;
    virtual void clearEntityVisibility()                                               = 0;
    virtual void clearReplayParticles()                                                = 0;
    virtual void setExportTimelineActive(bool active)                                  = 0;
    virtual void ageReplayParticles()                                                  = 0;

    // Optional replay resource packs
    [[nodiscard]] virtual bool mountReplayResourcePacks(std::filesystem::path const& replayFile) = 0;
    virtual void               unmountReplayResourcePacks()                                      = 0;

    // Optional memory audio. The name and audio bytes are borrowed for the duration of the call.
    [[nodiscard]] virtual bool playMemorySound(RuntimeMemorySoundRequest const& request) = 0;
    virtual void               clearMemorySoundCache()                                   = 0;
};

} // namespace playback::ports

#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::ports {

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
    int32_t localDimensionId{-1};
    bool    playerAvailable{false};
    bool    clientAvailable{false};
    bool    waitingForAck{false};
    bool    loadingScreenVisible{false};
    bool    readyToRender{false};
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
    using InboundPacketObserver = std::function<void(uint16_t packetId, std::string payload)>;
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
    [[nodiscard]] virtual std::filesystem::path            worldsRootPath() const            = 0;
    [[nodiscard]] virtual LivePose                         readLivePose() const              = 0;
    [[nodiscard]] virtual std::vector<WorldEntitySnapshot> queryWorldEntities() const        = 0;

    [[nodiscard]] virtual bool isOnGameThread() const noexcept = 0;
    [[nodiscard]] virtual std::optional<RuntimeVec3>
    clipCameraRay(RuntimeVec3 const& anchor, RuntimeVec3 const& target) const = 0;

    // Optional screen preview controls and world queries.
    [[nodiscard]] virtual std::string topScreenName() const { return {}; }
    virtual bool                      popTopScreenIfExpected(std::string_view /*expected*/) { return false; }
    virtual void                      setContainerKeepOpen(bool /*enabled*/) {}
    [[nodiscard]] virtual uint64_t    containerKeepOpenOverrides() const noexcept { return 0; }
    [[nodiscard]] virtual bool        hasEntity(int64_t /*uniqueId*/) const { return false; }
    [[nodiscard]] virtual bool hasBlockEntity(int32_t /*x*/, int32_t /*y*/, int32_t /*z*/) const { return false; }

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

    // Packet capture and replay streaming
    virtual void                   setInboundPacketObserver(InboundPacketObserver observer)                      = 0;
    virtual void                   setPacketCaptureEnabled(bool active)                                          = 0;
    virtual void                   setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) = 0;
    virtual void                   enqueueGameThread(GameThreadTask task)                                        = 0;
    [[nodiscard]] virtual bool     injectPacketOnGameThread(uint16_t packetId, std::string_view payload)         = 0;
    [[nodiscard]] virtual uint64_t subChunkRequestCount() const noexcept                                         = 0;
    [[nodiscard]] virtual std::vector<std::string> takePendingSubChunkRequests()                                 = 0;

    // Optional persistent replay updates. Block batches report the number of dropped entries.
    [[nodiscard]] virtual uint32_t
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& /*batch*/) {
        return 0;
    }
    [[nodiscard]] virtual bool
    applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& /*entry*/) {
        return false;
    }

    // Apply level time and dimension weather on the game thread.
    virtual void applyWorldTime(int32_t ticks)                      = 0;
    virtual void pinWeather(float rain, float lightning, float fog) = 0;
    virtual void setDaylightCycleStopped(bool stopped)              = 0;

    using EnvApplyCallback = std::function<void(bool applied)>;
    virtual void applyWorldTimeAsync(int32_t ticks, EnvApplyCallback onComplete) {
        applyWorldTime(ticks);
        if (onComplete) onComplete(true);
    }
    virtual void pinWeatherAsync(float rain, float lightning, float fog, EnvApplyCallback onComplete) {
        pinWeather(rain, lightning, fog);
        if (onComplete) onComplete(true);
    }
    virtual void setDaylightCycleStoppedAsync(bool stopped, EnvApplyCallback onComplete) {
        setDaylightCycleStopped(stopped);
        if (onComplete) onComplete(true);
    }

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

    // Optional replay resource packs
    [[nodiscard]] virtual bool mountReplayResourcePacks(std::filesystem::path const& /*replayFile*/) { return false; }
    virtual void               unmountReplayResourcePacks() {}

    // Optional memory audio. The name and audio bytes are borrowed for the duration of the call.
    virtual bool playMemorySound(RuntimeMemorySoundRequest const&) { return false; }
    virtual void clearMemorySoundCache() {}
};

} // namespace playback::ports

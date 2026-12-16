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

    virtual void requestDimensionTeleport(DimensionTeleportRequest request, Completion completion) = 0;
    [[nodiscard]] virtual DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept = 0;
    [[nodiscard]] virtual bool sendDimensionChangeAck() = 0;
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

    // Optional game-thread, screen preview and world queries.
    [[nodiscard]] virtual bool        isOnGameThread() const noexcept { return false; }
    [[nodiscard]] virtual std::string topScreenName() const { return {}; }
    virtual bool                      popTopScreenIfExpected(std::string_view /*expected*/) { return false; }
    virtual void                      setContainerKeepOpen(bool /*enabled*/) {}
    [[nodiscard]] virtual uint64_t    containerKeepOpenOverrides() const noexcept { return 0; }
    [[nodiscard]] virtual bool        hasEntity(int64_t /*uniqueId*/) const { return false; }
    [[nodiscard]] virtual bool hasBlockEntity(int32_t /*x*/, int32_t /*y*/, int32_t /*z*/) const { return false; }
    [[nodiscard]] virtual std::optional<RuntimeVec3>
    clipCameraRay(RuntimeVec3 const& /*anchor*/, RuntimeVec3 const& /*target*/) const {
        return std::nullopt;
    }

    // Camera, simulation and HUD controls
    virtual void applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) = 0;
    virtual void clearCameraOverride()                                                             = 0;
    virtual void setThirdPerson(bool thirdPerson)                                                  = 0;
    virtual void setSimulationPaused(bool paused)                                                  = 0;
    virtual void setLevelSimPaused(bool paused) { (void)paused; }
    virtual void setSimulationTimeScale(float speed)                                               = 0;
    virtual void setHudHidden(bool hidden)                                                         = 0;

    // Replay world lifecycle
    virtual void launchWorldAsync(std::string levelId, core::replay::ReplayWorldSpec spec, LaunchWorldCallback onResult) = 0;
    virtual void requestLeaveWorldAsync()                                                                   = 0;
    virtual void deleteWorldAsync(std::string levelId, std::filesystem::path worldsRoot)                    = 0;

    // Packet capture and replay streaming
    virtual void                   setInboundPacketObserver(InboundPacketObserver observer)                      = 0;
    virtual void                   setPacketCaptureEnabled(bool active)                                          = 0;
    virtual void                   setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) = 0;
    virtual void                   enqueueGameThread(GameThreadTask task)                                        = 0;
    [[nodiscard]] virtual bool     injectPacketOnGameThread(uint16_t packetId, std::string_view payload)         = 0;
    [[nodiscard]] virtual uint64_t subChunkRequestCount() const noexcept { return 0; }
    [[nodiscard]] virtual std::vector<std::string> takePendingSubChunkRequests() { return {}; }

    // Optional persistent replay updates. Block batches report the number of dropped entries.
    [[nodiscard]] virtual uint32_t
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& /*batch*/) {
        return 0;
    }
    [[nodiscard]] virtual bool
    applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& /*entry*/) {
        return false;
    }

    // Set the level time on the game thread. Default: no-op.
    virtual void applyWorldTime(int32_t /*ticks*/) {}
    // Write the dimension weather levels (rain, lightning, fog). Default: no-op.
    virtual void pinWeather(float /*rain*/, float /*lightning*/, float /*fog*/) {}
    // Freeze or release the daylight cycle (time-object stopped flag). Default: no-op.
    virtual void setDaylightCycleStopped(bool /*stopped*/) {}
    // Enable or disable visual world-environment hooks for the active replay session. Default: no-op.
    virtual void setWorldEnvActive(bool /*active*/) {}
    // Publish recorded world time state for visual hooks. Default: no-op.
    virtual void publishWorldTimeState(int /*recordedTicks*/, bool /*daylightRunning*/, float /*partialTick*/) {}
    // Publish optional time-of-day override for visual hooks. Default: no-op.
    virtual void publishWorldTimeOverride(std::optional<double> /*ticks*/) {}
    // Publish weather override mode for visual hooks. Default: no-op.
    virtual void publishWeatherOverride(core::replay::ReplayWeatherMode /*mode*/) {}
    // True when readLocalDimensionId reports real ids. Default false: the id is always unknown (-1),
    // so a replay backend must not wait on a dimension it can never observe. A runtime that can read
    // ids only after the local player exists reports false until the first id >= 0 of the session.
    [[nodiscard]] virtual bool supportsDimensionReads() const noexcept { return false; }
    // Local player dimension id, or -1 when unknown.
    [[nodiscard]] virtual int32_t readLocalDimensionId() const noexcept { return -1; }
    // True while a loading or progress screen covers a dimension transition.
    [[nodiscard]] virtual bool isDimensionTransitionScreenVisible() const noexcept { return false; }

    // Solid sky override, entity visibility, particles, export timeline, and replay resource packs. Default: no-op.
    virtual void               setSolidSky(bool /*enabled*/, uint32_t /*color*/) {}
    virtual void               setEntityVisibility(core::replay::EntityVisibilityState const& /*state*/) {}
    virtual void               clearEntityVisibility() {}
    virtual void               clearReplayParticles() {}
    virtual void               setExportTimelineActive(bool /*active*/) {}
    [[nodiscard]] virtual bool mountReplayResourcePacks(std::filesystem::path const& /*replayFile*/) { return false; }
    virtual void               unmountReplayResourcePacks() {}

    // The name and audio bytes are borrowed for the duration of the call.
    virtual bool playMemorySound(RuntimeMemorySoundRequest const&) { return false; }
    virtual void clearMemorySoundCache() {}
};

} // namespace playback::ports

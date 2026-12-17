#pragma once

#include "playback/audio/AudioHooks.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IWorldPicker.h"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::platform::android {

// Adapts AndroidGameRuntime to the platform-independent ports::IGameRuntime interface.
class AndroidGameRuntimePort final : public ports::IGameRuntime, public ports::IWorldPicker {
public:
    AndroidGameRuntimePort();
    ~AndroidGameRuntimePort() override;

    [[nodiscard]] ports::RuntimeCapabilities capabilities() const noexcept override;
    bool                                     playMemorySound(ports::RuntimeMemorySoundRequest const& request) override;
    void                                     clearMemorySoundCache() override;

    [[nodiscard]] bool                                    isInWorld() const noexcept override;
    [[nodiscard]] bool                                    isInServer() const noexcept override;
    [[nodiscard]] bool                                    isLeaveWorldDone() const noexcept override;
    [[nodiscard]] std::filesystem::path                   worldsRootPath() const override;
    [[nodiscard]] ports::LivePose                         readLivePose() const override;
    [[nodiscard]] uint64_t                                worldSessionId() const noexcept override;
    [[nodiscard]] ports::ActiveWorldIdentity              activeWorldIdentity() const override;
    [[nodiscard]] ports::LocalIdentitySnapshot            readLocalIdentity() const override;
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override;
    [[nodiscard]] bool                                    isOnGameThread() const noexcept override;
    [[nodiscard]] std::string                             topScreenName() const override;
    bool                                                  popTopScreenIfExpected(std::string_view expected) override;
    [[nodiscard]] bool                                    setContainerKeepOpen(bool enabled) override;
    [[nodiscard]] uint64_t                                containerKeepOpenOverrides() const noexcept override;
    [[nodiscard]] bool                                    hasEntity(int64_t uniqueId) const override;
    [[nodiscard]] bool hasBlockEntity(int32_t x, int32_t y, int32_t z) const override;
    [[nodiscard]] std::optional<ports::RuntimeVec3>
    clipCameraRay(ports::RuntimeVec3 const& anchor, ports::RuntimeVec3 const& target) const override;

    void applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) override;
    void clearCameraOverride() override;
    void setThirdPerson(bool thirdPerson) override;
    void setSimulationPaused(bool paused) override;
    void setSimulationTimeScale(float speed) override;
    void setLevelSimPaused(bool paused) override;
    void
    applyWorldTimeAsync(int32_t ticks, EnvApplyCallback onComplete, ports::WorldWriteGuard const& guard = {}) override;
    void pinWeatherAsync(
        float                         rain,
        float                         lightning,
        float                         fog,
        bool                          writeFog,
        EnvApplyCallback              onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override;
    void setDaylightCycleStoppedAsync(
        bool                          stopped,
        EnvApplyCallback              onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override;
    void               setWorldEnvActive(bool active) override;
    void               publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) override;
    void               publishWorldTimeOverride(std::optional<double> ticks) override;
    void               publishWeatherOverride(core::replay::ReplayWeatherMode mode) override;
    void               setSolidSky(bool enabled, uint32_t color) override;
    void               setEntityVisibility(core::replay::EntityVisibilityState const& state) override;
    void               clearEntityVisibility() override;
    void               clearReplayParticles() override;
    void               ageReplayParticles() override;
    void               setExportTimelineActive(bool active) override;
    [[nodiscard]] bool mountReplayResourcePacks(std::filesystem::path const& replayFile) override;
    [[nodiscard]] bool unmountReplayResourcePacks() override;
    [[nodiscard]] ports::IDimensionRuntime& dimensionRuntime() noexcept override;
    void                                    setHudHidden(bool hidden) override;

    void
    launchWorldAsync(std::string levelId, core::replay::ReplayWorldSpec spec, LaunchWorldCallback onResult) override;
    void cancelPendingWorldLaunch() override;
    void requestLeaveWorldAsync() override;
    void deleteWorldAsync(std::string levelId, std::filesystem::path worldsRoot) override;

    void               setInboundPacketObserver(InboundPacketObserver observer) override;
    void               setPacketCaptureEnabled(bool active) override;
    void               setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) override;
    void               enqueueGameThread(GameThreadTask task) override;
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t packetId, std::string_view payload) override;
    [[nodiscard]] ports::PersistentBlockApplyResult
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) override;
    [[nodiscard]] bool
    applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry) override;
    [[nodiscard]] uint64_t                 subChunkRequestCount() const noexcept override;
    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override;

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

private:
    class DimensionRuntimeAdapter final : public ports::IDimensionRuntime {
    public:
        void requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion completion) override;
        [[nodiscard]] ports::DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept override;
        [[nodiscard]] bool                               sendDimensionChangeAck() override;
    };
    DimensionRuntimeAdapter mDimensionRuntime;

    struct DeferredSoundReleases;
    void                                   drainDeferredSoundReleases();
    std::shared_ptr<DeferredSoundReleases> mDeferredSoundReleases;

    // A playback holds its own reference while clear/eviction retires the cache entry.
    using MemorySounds = std::unordered_map<uint64_t, std::shared_ptr<void>>;
    std::mutex                       mMemorySoundMutex;
    audio::hooks::FmodSystemSnapshot mMemorySoundSystem{};
    uint64_t                         mMemorySoundEpoch{};
    MemorySounds                     mMemorySounds;
    std::deque<uint64_t>             mMemorySoundOrder;
};

} // namespace playback::platform::android

#pragma once

#include "playback/ports/IGameRuntime.h"

#include <mutex>
#include <thread>

namespace playback::platform::windows::replay {
struct WindowsReplayContext;
}

namespace playback::platform::windows {

class WindowsGameRuntime final : public ports::IGameRuntime, public ports::IDimensionRuntime {
public:
    using FovProvider = std::function<float()>;

    void                                        setReplayContext(replay::WindowsReplayContext* context) noexcept;
    [[nodiscard]] replay::WindowsReplayContext* replayContext() const noexcept;

    [[nodiscard]] ports::RuntimeCapabilities capabilities() const noexcept override;
    [[nodiscard]] ports::IDimensionRuntime&  dimensionRuntime() noexcept override { return *this; }

    void               setFovProvider(FovProvider provider);
    void               markGameThread() noexcept;
    [[nodiscard]] bool isOnGameThread() const noexcept override;
    void               enqueueGameThread(GameThreadTask task) override;
    void               drainGameThreadTasks();

    [[nodiscard]] uint64_t worldSessionId() const noexcept override;
    uint64_t               bumpWorldSession() noexcept;
    void                   setWorldSessionId(uint64_t id) noexcept;

    void               setInboundPacketObserver(InboundPacketObserver observer) override;
    void               emitObservedInboundPacket(ports::ObservedInboundPacket packet);
    void               setPacketCaptureEnabled(bool active) override;
    [[nodiscard]] bool isPacketCaptureEnabled() const noexcept;

    [[nodiscard]] bool                               isInWorld() const noexcept override;
    [[nodiscard]] bool                               isInServer() const noexcept override;
    [[nodiscard]] bool                               isLeaveWorldDone() const noexcept override { return !isInWorld(); }
    [[nodiscard]] ports::LocalIdentitySnapshot       readLocalIdentity() const override;
    [[nodiscard]] ports::LivePose                    readLivePose() const override;
    [[nodiscard]] ports::ActiveWorldIdentity         activeWorldIdentity() const override;
    [[nodiscard]] std::filesystem::path              worldsRootPath() const override { return {}; }
    [[nodiscard]] std::string                        topScreenName() const override;
    [[nodiscard]] ports::DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept override;

    [[nodiscard]] bool sendDimensionChangeAck() override;
    void requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion onComplete) override;
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }
    [[nodiscard]] std::optional<ports::RuntimeVec3>
    clipCameraRay(ports::RuntimeVec3 const&, ports::RuntimeVec3 const&) const override {
        return {};
    }
    bool                   popTopScreenIfExpected(std::string_view) override;
    [[nodiscard]] bool     setContainerKeepOpen(bool enabled) override;
    [[nodiscard]] uint64_t containerKeepOpenOverrides() const noexcept override;
    [[nodiscard]] bool     hasEntity(int64_t) const override;
    [[nodiscard]] bool     hasBlockEntity(int32_t, int32_t, int32_t) const override;

    void applyCameraOverride(float, float, float, float, float, float) override {}
    void clearCameraOverride() override {}
    void setThirdPerson(bool) override {}
    void setSimulationPaused(bool) override;
    void setLevelSimPaused(bool) override;
    void setSimulationTimeScale(float) override;
    void setHudHidden(bool) override;

    void launchWorldAsync(std::string, core::replay::ReplayWorldSpec, LaunchWorldCallback onResult) override;
    void cancelPendingWorldLaunch() override;
    void requestLeaveWorldAsync() override {}
    void deleteWorldAsync(std::string, std::filesystem::path) override {}
    void setReplayIsolation(bool, bool, bool) override;
    [[nodiscard]] bool                     injectPacketOnGameThread(uint16_t, std::string_view) override;
    [[nodiscard]] uint64_t                 subChunkRequestCount() const noexcept override { return 0; }
    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override { return {}; }
    [[nodiscard]] ports::PersistentBlockApplyResult
                       applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const&) override;
    [[nodiscard]] bool applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const&) override;

    void applyWorldTime(int32_t) override;
    void pinWeather(float, float, float) override;
    void primeWeatherRendererIfNeeded();
    void setDaylightCycleStopped(bool) override;
    void applyWorldTimeAsync(int32_t, EnvApplyCallback onComplete, ports::WorldWriteGuard const& guard = {}) override;
    void pinWeatherAsync(
        float,
        float,
        float,
        EnvApplyCallback              onComplete,
        ports::WorldWriteGuard const& guard = {}
    ) override;
    void
    setDaylightCycleStoppedAsync(bool, EnvApplyCallback onComplete, ports::WorldWriteGuard const& guard = {}) override;
    void               setWorldEnvActive(bool) override;
    void               publishWorldTimeState(int, bool, float) override;
    void               publishWorldTimeOverride(std::optional<double>) override;
    void               publishWeatherOverride(core::replay::ReplayWeatherMode) override;
    void               setSolidSky(bool, uint32_t) override {}
    void               setEntityVisibility(core::replay::EntityVisibilityState const&) override {}
    void               clearEntityVisibility() override {}
    void               clearReplayParticles() override;
    void               ageReplayParticles() override;
    void               setExportTimelineActive(bool) override;
    [[nodiscard]] bool mountReplayResourcePacks(std::filesystem::path const&) override { return false; }
    void               unmountReplayResourcePacks() override {}
    [[nodiscard]] bool playMemorySound(ports::RuntimeMemorySoundRequest const&) override;
    void               clearMemorySoundCache() override;

private:
    replay::WindowsReplayContext* mReplayContext{nullptr};

    std::atomic<uint64_t>        mWorldSessionId{1};
    std::atomic<bool>            mPacketCaptureEnabled{false};
    std::atomic<std::thread::id> mGameThreadId{};
    mutable std::mutex           mCallbackMutex;
    FovProvider                  mFovProvider;
    InboundPacketObserver        mInboundPacketObserver;
    std::mutex                   mTaskMutex;
    std::vector<GameThreadTask>  mTasks;
};

} // namespace playback::platform::windows

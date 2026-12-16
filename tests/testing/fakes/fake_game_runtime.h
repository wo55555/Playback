#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/ports/IGameRuntime.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::testing::fakes {

class FakeGameRuntime final : public ports::IGameRuntime, public ports::IDimensionRuntime {
public:
    [[nodiscard]] ports::RuntimeCapabilities capabilities() const noexcept override { return caps; }
    [[nodiscard]] uint64_t                   worldSessionId() const noexcept override { return sessionId; }
    [[nodiscard]] ports::ActiveWorldIdentity activeWorldIdentity() const override {
        auto identity = worldIdentity;
        if (identity.worldSessionId == 0) identity.worldSessionId = sessionId;
        if (!identity.isRemoteServer) identity.isRemoteServer = inServer;
        return identity;
    }
    [[nodiscard]] ports::LocalIdentitySnapshot readLocalIdentity() const override { return localIdentity; }

    [[nodiscard]] bool isInWorld() const noexcept override { return inWorld; }
    [[nodiscard]] bool isInServer() const noexcept override { return inServer; }
    [[nodiscard]] bool isLeaveWorldDone() const noexcept override { return leaveWorldDone; }

    [[nodiscard]] std::filesystem::path worldsRootPath() const override { return worldsRoot; }

    [[nodiscard]] ports::LivePose readLivePose() const override { return livePose; }

    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return worldEntities; }

    [[nodiscard]] bool        isOnGameThread() const noexcept override { return onGameThread; }
    [[nodiscard]] std::string topScreenName() const override { return topScreen; }
    bool                      popTopScreenIfExpected(std::string_view expected) override {
        if (topScreen != expected) return false;
        poppedScreens.emplace_back(expected);
        if (!delayScreenPop) topScreen = "hud_screen";
        return true;
    }
    [[nodiscard]] bool setContainerKeepOpen(bool enabled) override {
        containerKeepOpenHistory.push_back(enabled);
        return !enabled || containerKeepOpenResult;
    }
    [[nodiscard]] uint64_t containerKeepOpenOverrides() const noexcept override { return 0; }
    [[nodiscard]] bool     hasEntity(int64_t id) const override { return knownEntities.contains(id); }
    [[nodiscard]] bool     hasBlockEntity(int32_t x, int32_t y, int32_t z) const override {
        return knownBlockEntities.contains({x, y, z});
    }
    [[nodiscard]] std::optional<ports::RuntimeVec3>
    clipCameraRay(ports::RuntimeVec3 const& anchor, ports::RuntimeVec3 const& target) const override {
        return raycastClipFn ? raycastClipFn(anchor, target) : std::nullopt;
    }

    void applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) override {
        cameraOverride = ports::LivePose{x, y, z, yaw, pitch, fov, true};
        ++cameraOverrideCalls;
    }

    void clearCameraOverride() override {
        cameraOverride.reset();
        ++clearCameraOverrideCalls;
    }

    void setThirdPerson(bool enabled) override { thirdPerson = enabled; }
    void setSimulationPaused(bool paused) override { simulationPaused = paused; }
    void setLevelSimPaused(bool paused) override {
        levelSimPaused = paused;
        ++setLevelSimPausedCalls;
    }
    void setSimulationTimeScale(float speed) override { simulationTimeScale = speed; }
    void setHudHidden(bool hidden) override { hudHidden = hidden; }

    void
    launchWorldAsync(std::string levelId, core::replay::ReplayWorldSpec spec, LaunchWorldCallback onResult) override {
        lastLaunchedLevelName = spec.levelName;
        lastLaunchedSpec      = spec;
        launchedWorlds.emplace_back(std::move(levelId), spec.levelName);
        if (onResult) {
            onResult(launchShouldSucceed, launchError);
        }
    }

    void requestLeaveWorldAsync() override { ++leaveWorldCalls; }

    void deleteWorldAsync(std::string levelId, std::filesystem::path root) override {
        deletedWorlds.emplace_back(std::move(levelId), std::move(root));
    }

    void cancelPendingWorldLaunch() override { ++cancelPendingWorldLaunchCalls; }

    void setInboundPacketObserver(InboundPacketObserver observer) override {
        inboundPacketObserver = std::move(observer);
    }

    void setPacketCaptureEnabled(bool active) override { packetCaptureEnabled = active; }

    void setReplayIsolation(bool active, bool worldJoined, bool suppressSubTick) override {
        replayIsolationActive = active;
        replayWorldJoined     = worldJoined;
        suppressServerSubTick = suppressSubTick;
    }

    void enqueueGameThread(GameThreadTask task) override {
        if (!task) {
            return;
        }
        if (autoRunGameThreadTasks) {
            task();
            return;
        }
        pendingGameThreadTasks.push_back(std::move(task));
    }

    [[nodiscard]] bool injectPacketOnGameThread(uint16_t packetId, std::string_view payload) override {
        injectedPackets.emplace_back(packetId, std::string(payload));
        return injectPacketResult;
    }

    [[nodiscard]] ports::PersistentBlockApplyResult
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) override {
        appliedPersistentBlockBatches.push_back(batch);
        persistentCallOrder.emplace_back("blocks");
        auto const count   = static_cast<uint32_t>(batch.entries.size());
        auto const dropped = std::min(count, persistentBlockDropCount);
        return {.applied = count - dropped, .dropped = dropped};
    }

    [[nodiscard]] bool
    applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry) override {
        appliedPersistentItemUpdates.push_back(entry);
        persistentCallOrder.emplace_back("item");
        return persistentItemResult;
    }

    [[nodiscard]] uint64_t subChunkRequestCount() const noexcept override { return subChunkRequestsCount; }

    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override {
        std::vector<std::string> out;
        out.swap(pendingSubChunkRequests);
        return out;
    }

    struct PublishedWorldTimeState {
        int   recordedTicks{0};
        bool  daylightRunning{false};
        float partialTick{0.0f};
    };

    struct SolidSkyState {
        bool     enabled{false};
        uint32_t color{0};
    };

    void
    applyWorldTimeAsync(int32_t ticks, EnvApplyCallback complete, ports::WorldWriteGuard const& guard = {}) override {
        lastWorldTimeWriteGuard = guard;
        lastWorldWriteGuard     = guard;
        appliedWorldTimes.push_back(ticks);
        if (complete) complete(true);
    }
    void pinWeatherAsync(
        float                         rain,
        float                         lightning,
        float                         fog,
        bool                          writeFog,
        EnvApplyCallback              complete,
        ports::WorldWriteGuard const& guard = {}
    ) override {
        lastWeatherWriteGuard = guard;
        lastWorldWriteGuard   = guard;
        lastWriteFog          = writeFog;
        if (!writeFog) fog = pinnedWeather ? std::get<2>(*pinnedWeather) : 0.0f;
        pinnedWeather = {rain, lightning, fog};
        if (complete) complete(true);
    }
    void setDaylightCycleStoppedAsync(
        bool                          stopped,
        EnvApplyCallback              complete,
        ports::WorldWriteGuard const& guard = {}
    ) override {
        lastDaylightWriteGuard = guard;
        lastWorldWriteGuard    = guard;
        daylightStoppedCalls.push_back(stopped);
        if (complete) complete(true);
    }
    bool mountReplayResourcePacks(std::filesystem::path const&) override { return false; }
    bool unmountReplayResourcePacks() override { return unmountResult; }
    bool playMemorySound(ports::RuntimeMemorySoundRequest const&) override { return false; }
    void clearMemorySoundCache() override {}

    void setWorldEnvActive(bool active) override { worldEnvActiveCalls.push_back(active); }

    void publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) override {
        publishedWorldTimeStates.push_back(PublishedWorldTimeState{recordedTicks, daylightRunning, partialTick});
    }

    void publishWorldTimeOverride(std::optional<double> ticks) override {
        publishedWorldTimeOverrides.push_back(ticks);
    }

    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override {
        publishedWeatherOverrides.push_back(mode);
    }

    void setSolidSky(bool enabled, uint32_t color) override { solidSkyCalls.push_back(SolidSkyState{enabled, color}); }

    void setEntityVisibility(core::replay::EntityVisibilityState const& state) override {
        entityVisibilityCalls.push_back(state);
    }

    void clearEntityVisibility() override { ++clearEntityVisibilityCalls; }

    void clearReplayParticles() override { ++clearReplayParticlesCalls; }
    void ageReplayParticles() override { ++ageReplayParticlesCalls; }

    void setExportTimelineActive(bool active) override { exportTimelineActiveCalls.push_back(active); }

    [[nodiscard]] ports::IDimensionRuntime& dimensionRuntime() noexcept override { return *this; }

    void requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion completion) override {
        teleportRequests.push_back(std::move(request));
        teleportCompletions.push_back(std::move(completion));
        if (autoCompleteTeleport) completeTeleport(teleportRequests.size() - 1, teleportResult);
    }

    void completeTeleport(std::size_t index, ports::DimensionTeleportStatus status) {
        auto completion = teleportCompletions.at(index);
        if (completion) completion({teleportRequests.at(index).generation, status});
    }

    [[nodiscard]] ports::DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept override {
        return dimensionSnapshot;
    }

    [[nodiscard]] bool sendDimensionChangeAck() override {
        ++ackCalls;
        return ackResult;
    }

    void emitInboundPacket(
        uint16_t                packetId,
        std::string             payload,
        std::optional<uint32_t> serializationMode = std::nullopt
    ) {
        if (inboundPacketObserver) {
            inboundPacketObserver(ports::ObservedInboundPacket{packetId, std::move(payload), serializationMode});
        }
    }

    void discardGameThreadTasks() { pendingGameThreadTasks.clear(); }

    void drainGameThreadTasks() {
        while (!pendingGameThreadTasks.empty()) {
            std::vector<GameThreadTask> tasks;
            tasks.swap(pendingGameThreadTasks);
            for (auto& task : tasks) {
                if (task) {
                    task();
                }
            }
        }
    }

    void pushSubChunkRequest(std::string payload) {
        pendingSubChunkRequests.push_back(std::move(payload));
        ++subChunkRequestsCount;
    }

    ports::RuntimeCapabilities caps{
        .packetCodec     = true,
        .dimensionChange = true,
        .solidSky        = true,
        .clientTick      = true,
    };
    uint64_t                                sessionId{1};
    ports::ActiveWorldIdentity              worldIdentity{};
    ports::LocalIdentitySnapshot            localIdentity{};
    bool                                    inWorld{false};
    bool                                    inServer{false};
    bool                                    leaveWorldDone{true};
    std::filesystem::path                   worldsRoot;
    ports::LivePose                         livePose;
    std::vector<ports::WorldEntitySnapshot> worldEntities;
    bool                                    launchShouldSucceed{true};
    std::string                             launchError;
    bool                                    autoRunGameThreadTasks{true};
    bool                                    injectPacketResult{true};

    std::vector<core::format::PersistentBlockUpdates>    appliedPersistentBlockBatches;
    std::vector<core::format::PersistentItemUpdateEntry> appliedPersistentItemUpdates;
    std::vector<std::string>                             persistentCallOrder;
    uint32_t                                             persistentBlockDropCount{0};
    bool                                                 persistentItemResult{false};

    bool                                            onGameThread{false};
    std::string                                     topScreen;
    bool                                            delayScreenPop{false};
    std::vector<std::string>                        poppedScreens;
    bool                                            containerKeepOpenResult{true};
    std::vector<bool>                               containerKeepOpenHistory;
    std::set<int64_t>                               knownEntities;
    std::set<std::tuple<int32_t, int32_t, int32_t>> knownBlockEntities;
    std::function<std::optional<ports::RuntimeVec3>(ports::RuntimeVec3 const&, ports::RuntimeVec3 const&)>
        raycastClipFn;

    std::optional<ports::LivePose>                             cameraOverride;
    int                                                        cameraOverrideCalls{0};
    int                                                        clearCameraOverrideCalls{0};
    bool                                                       thirdPerson{false};
    bool                                                       simulationPaused{false};
    bool                                                       levelSimPaused{false};
    int                                                        setLevelSimPausedCalls{0};
    float                                                      simulationTimeScale{1.0f};
    bool                                                       hudHidden{false};
    std::string                                                lastLaunchedLevelName;
    std::optional<core::replay::ReplayWorldSpec>               lastLaunchedSpec;
    std::vector<std::pair<std::string, std::string>>           launchedWorlds;
    int                                                        cancelPendingWorldLaunchCalls{0};
    int                                                        leaveWorldCalls{0};
    std::vector<std::pair<std::string, std::filesystem::path>> deletedWorlds;
    InboundPacketObserver                                      inboundPacketObserver;
    bool                                                       packetCaptureEnabled{false};
    bool                                                       replayIsolationActive{false};
    bool                                                       replayWorldJoined{false};
    bool                                                       suppressServerSubTick{false};
    std::vector<std::pair<uint16_t, std::string>>              injectedPackets;
    std::vector<GameThreadTask>                                pendingGameThreadTasks;
    std::vector<std::string>                                   pendingSubChunkRequests;
    uint64_t                                                   subChunkRequestsCount{0};
    std::vector<int32_t>                                       appliedWorldTimes;
    std::optional<std::tuple<float, float, float>>             pinnedWeather;
    bool                                                       lastWriteFog{false};
    bool                                                       unmountResult{true};
    std::vector<bool>                                          daylightStoppedCalls;
    std::optional<ports::WorldWriteGuard>                      lastWorldTimeWriteGuard;
    std::optional<ports::WorldWriteGuard>                      lastWeatherWriteGuard;
    std::optional<ports::WorldWriteGuard>                      lastDaylightWriteGuard;
    std::optional<ports::WorldWriteGuard>                      lastWorldWriteGuard;
    std::vector<bool>                                          worldEnvActiveCalls;
    std::vector<PublishedWorldTimeState>                       publishedWorldTimeStates;
    std::vector<std::optional<double>>                         publishedWorldTimeOverrides;
    std::vector<core::replay::ReplayWeatherMode>               publishedWeatherOverrides;
    std::vector<SolidSkyState>                                 solidSkyCalls;
    std::vector<core::replay::EntityVisibilityState>           entityVisibilityCalls;
    int                                                        clearEntityVisibilityCalls{0};
    int                                                        clearReplayParticlesCalls{0};
    int                                                        ageReplayParticlesCalls{0};
    std::vector<bool>                                          exportTimelineActiveCalls;

    std::vector<ports::DimensionTeleportRequest> teleportRequests;
    std::vector<Completion>                      teleportCompletions;
    bool                                         autoCompleteTeleport{true};
    ports::DimensionTeleportStatus               teleportResult{ports::DimensionTeleportStatus::Succeeded};
    ports::DimensionTransitionSnapshot           dimensionSnapshot{
                  .localDimensionId     = 0,
                  .playerAvailable      = true,
                  .clientAvailable      = true,
                  .waitingForAck        = false,
                  .loadingScreenVisible = false,
                  .readyToRender        = true,
    };
    bool ackResult{true};
    int  ackCalls{0};
};

} // namespace playback::testing::fakes

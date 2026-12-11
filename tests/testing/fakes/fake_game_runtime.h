#pragma once

#include "playback/ports/IGameRuntime.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::testing::fakes {

class FakeGameRuntime final : public ports::IGameRuntime {
public:
    [[nodiscard]] ports::RuntimeCapabilities capabilities() const noexcept override { return caps; }

    [[nodiscard]] bool isInWorld() const noexcept override { return inWorld; }
    [[nodiscard]] bool isInServer() const noexcept override { return inServer; }
    [[nodiscard]] bool isLeaveWorldDone() const noexcept override { return leaveWorldDone; }

    [[nodiscard]] std::filesystem::path worldsRootPath() const override { return worldsRoot; }

    [[nodiscard]] ports::LivePose readLivePose() const override { return livePose; }

    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return worldEntities; }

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
    void setSimulationTimeScale(float speed) override { simulationTimeScale = speed; }
    void setHudHidden(bool hidden) override { hudHidden = hidden; }

    void launchWorldAsync(std::string levelId, std::string levelName, LaunchWorldCallback onResult) override {
        launchedWorlds.emplace_back(std::move(levelId), std::move(levelName));
        if (onResult) {
            onResult(launchShouldSucceed, launchError);
        }
    }

    void requestLeaveWorldAsync() override { ++leaveWorldCalls; }

    void deleteWorldAsync(std::string levelId, std::filesystem::path root) override {
        deletedWorlds.emplace_back(std::move(levelId), std::move(root));
    }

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

    [[nodiscard]] uint64_t subChunkRequestCount() const noexcept override { return subChunkRequestsCount; }

    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override {
        std::vector<std::string> out;
        out.swap(pendingSubChunkRequests);
        return out;
    }

    void applyWorldTime(int32_t ticks) override { appliedWorldTimes.push_back(ticks); }

    void pinWeather(float rain, float lightning, float fog) override { pinnedWeather = {rain, lightning, fog}; }

    void setDaylightCycleStopped(bool stopped) override { daylightStoppedCalls.push_back(stopped); }

    [[nodiscard]] bool supportsDimensionReads() const noexcept override { return dimensionReadsSupported; }

    [[nodiscard]] int32_t readLocalDimensionId() const noexcept override { return localDimensionId; }

    [[nodiscard]] bool isDimensionTransitionScreenVisible() const noexcept override {
        return dimensionTransitionScreenVisible;
    }

    void emitInboundPacket(uint16_t packetId, std::string payload) {
        if (inboundPacketObserver) {
            inboundPacketObserver(packetId, std::move(payload));
        }
    }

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

    ports::RuntimeCapabilities              caps;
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

    std::optional<ports::LivePose>                             cameraOverride;
    int                                                        cameraOverrideCalls{0};
    int                                                        clearCameraOverrideCalls{0};
    bool                                                       thirdPerson{false};
    bool                                                       simulationPaused{false};
    float                                                      simulationTimeScale{1.0f};
    bool                                                       hudHidden{false};
    std::vector<std::pair<std::string, std::string>>           launchedWorlds;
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
    std::vector<bool>                                          daylightStoppedCalls;
    // Existing backend tests observe dimension ids, so the fake reports them unless a test opts out.
    bool    dimensionReadsSupported{true};
    int32_t localDimensionId{-1};
    bool    dimensionTransitionScreenVisible{false};
};

} // namespace playback::testing::fakes

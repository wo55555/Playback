#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/ports/IGameRuntime.h"
#include "testing/fakes/fake_game_runtime.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "testing/test_framework.h"

namespace playback::testing {
namespace {

class MinimalGameRuntime final : public ports::IGameRuntime {
public:
    [[nodiscard]] ports::RuntimeCapabilities              capabilities() const noexcept override { return {}; }
    [[nodiscard]] bool                                    isInWorld() const noexcept override { return false; }
    [[nodiscard]] bool                                    isInServer() const noexcept override { return false; }
    [[nodiscard]] bool                                    isLeaveWorldDone() const noexcept override { return true; }
    [[nodiscard]] std::filesystem::path                   worldsRootPath() const override { return {}; }
    [[nodiscard]] ports::LivePose                         readLivePose() const override { return {}; }
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }

    void applyCameraOverride(float, float, float, float, float, float) override {}
    void clearCameraOverride() override {}
    void setThirdPerson(bool) override {}
    void setSimulationPaused(bool) override {}
    void setSimulationTimeScale(float) override {}
    void setHudHidden(bool) override {}

    void launchWorldAsync(std::string, std::string, LaunchWorldCallback) override {}
    void requestLeaveWorldAsync() override {}
    void deleteWorldAsync(std::string, std::filesystem::path) override {}

    void               setInboundPacketObserver(InboundPacketObserver) override {}
    void               setPacketCaptureEnabled(bool) override {}
    void               setReplayIsolation(bool, bool, bool) override {}
    void               enqueueGameThread(GameThreadTask) override {}
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t, std::string_view) override { return false; }
};

struct PublishedTimeState {
    int   recordedTicks{0};
    bool  daylightRunning{false};
    float partialTick{0.0f};
};

class RecordingWorldEnvRuntime final : public ports::IGameRuntime {
public:
    [[nodiscard]] ports::RuntimeCapabilities capabilities() const noexcept override { return base.capabilities(); }
    [[nodiscard]] bool                       isInWorld() const noexcept override { return base.isInWorld(); }
    [[nodiscard]] bool                       isInServer() const noexcept override { return base.isInServer(); }
    [[nodiscard]] bool                  isLeaveWorldDone() const noexcept override { return base.isLeaveWorldDone(); }
    [[nodiscard]] std::filesystem::path worldsRootPath() const override { return base.worldsRootPath(); }
    [[nodiscard]] ports::LivePose       readLivePose() const override { return base.readLivePose(); }
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override {
        return base.queryWorldEntities();
    }

    void applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) override {
        base.applyCameraOverride(x, y, z, yaw, pitch, fov);
    }
    void clearCameraOverride() override { base.clearCameraOverride(); }
    void setThirdPerson(bool enabled) override { base.setThirdPerson(enabled); }
    void setSimulationPaused(bool paused) override { base.setSimulationPaused(paused); }
    void setSimulationTimeScale(float speed) override { base.setSimulationTimeScale(speed); }
    void setHudHidden(bool hidden) override { base.setHudHidden(hidden); }

    void launchWorldAsync(std::string levelId, std::string levelName, LaunchWorldCallback onResult) override {
        base.launchWorldAsync(std::move(levelId), std::move(levelName), std::move(onResult));
    }
    void requestLeaveWorldAsync() override { base.requestLeaveWorldAsync(); }
    void deleteWorldAsync(std::string levelId, std::filesystem::path root) override {
        base.deleteWorldAsync(std::move(levelId), std::move(root));
    }

    void setInboundPacketObserver(InboundPacketObserver observer) override {
        base.setInboundPacketObserver(std::move(observer));
    }
    void setPacketCaptureEnabled(bool active) override { base.setPacketCaptureEnabled(active); }
    void setReplayIsolation(bool active, bool worldJoined, bool suppressSubTick) override {
        base.setReplayIsolation(active, worldJoined, suppressSubTick);
    }
    void               enqueueGameThread(GameThreadTask task) override { base.enqueueGameThread(std::move(task)); }
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t packetId, std::string_view payload) override {
        return base.injectPacketOnGameThread(packetId, payload);
    }
    [[nodiscard]] uint64_t subChunkRequestCount() const noexcept override { return base.subChunkRequestCount(); }
    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override {
        return base.takePendingSubChunkRequests();
    }

    void applyWorldTime(int32_t ticks) override { base.applyWorldTime(ticks); }
    void pinWeather(float rain, float lightning, float fog) override { base.pinWeather(rain, lightning, fog); }
    void setDaylightCycleStopped(bool stopped) override { base.setDaylightCycleStopped(stopped); }

    void setWorldEnvActive(bool active) override { worldEnvActiveCalls.push_back(active); }
    void publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) override {
        publishedTimeStates.push_back(PublishedTimeState{recordedTicks, daylightRunning, partialTick});
    }
    void publishWorldTimeOverride(std::optional<double> ticks) override { publishedTimeOverrides.push_back(ticks); }
    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override {
        publishedWeatherOverrides.push_back(mode);
    }

    [[nodiscard]] bool    supportsDimensionReads() const noexcept override { return base.supportsDimensionReads(); }
    [[nodiscard]] int32_t readLocalDimensionId() const noexcept override { return base.readLocalDimensionId(); }
    [[nodiscard]] bool    isDimensionTransitionScreenVisible() const noexcept override {
        return base.isDimensionTransitionScreenVisible();
    }

    bool playMemorySound(ports::RuntimeMemorySoundRequest const& request) override {
        memorySounds.push_back(request);
        return true;
    }
    void clearMemorySoundCache() override { ++memoryCacheClears; }

    std::vector<ports::RuntimeMemorySoundRequest> memorySounds;
    int                                           memoryCacheClears{0};
    fakes::FakeGameRuntime                       base;
    std::vector<bool>                            worldEnvActiveCalls;
    std::vector<PublishedTimeState>              publishedTimeStates;
    std::vector<std::optional<double>>           publishedTimeOverrides;
    std::vector<core::replay::ReplayWeatherMode> publishedWeatherOverrides;
};

std::string encodeSetTimePayload(int32_t ticks) {
    core::format::ByteBuffer buf;
    buf.writeVarInt(ticks);
    return std::string(buf.view());
}

TEST(GameRuntimeReplaySupportTest, InterfaceDefaultsAreUnknownAndHidden) {
    MinimalGameRuntime runtime;
    EXPECT_FALSE(runtime.supportsDimensionReads());
    EXPECT_EQ(runtime.readLocalDimensionId(), -1);
    EXPECT_FALSE(runtime.isDimensionTransitionScreenVisible());
}

TEST(GameRuntimeReplaySupportTest, InterfaceDefaultWritesAreNoOps) {
    MinimalGameRuntime runtime;
    runtime.applyWorldTime(12000);
    runtime.pinWeather(1.0f, 0.5f, 0.25f);
    runtime.setDaylightCycleStopped(true);
    runtime.setWorldEnvActive(true);
    runtime.publishWorldTimeState(12000, true, 0.25f);
    runtime.publishWorldTimeOverride(6000.0);
    runtime.publishWeatherOverride(core::replay::ReplayWeatherMode::Rain);
    EXPECT_EQ(runtime.readLocalDimensionId(), -1);
    EXPECT_FALSE(runtime.isDimensionTransitionScreenVisible());
}

TEST(GameRuntimeReplaySupportTest, FakeRecordsWorldTimeAndWeather) {
    fakes::FakeGameRuntime runtime;
    runtime.applyWorldTime(0);
    runtime.applyWorldTime(18000);
    runtime.pinWeather(0.75f, 1.0f, 0.25f);

    ASSERT_EQ(runtime.appliedWorldTimes.size(), 2u);
    EXPECT_EQ(runtime.appliedWorldTimes[0], 0);
    EXPECT_EQ(runtime.appliedWorldTimes[1], 18000);
    ASSERT_TRUE(runtime.pinnedWeather.has_value());
    EXPECT_FLOAT_EQ(std::get<0>(*runtime.pinnedWeather), 0.75f);
    EXPECT_FLOAT_EQ(std::get<1>(*runtime.pinnedWeather), 1.0f);
    EXPECT_FLOAT_EQ(std::get<2>(*runtime.pinnedWeather), 0.25f);
}

TEST(GameRuntimeReplaySupportTest, FakeReturnsConfiguredDimensionAndScreen) {
    fakes::FakeGameRuntime runtime;
    EXPECT_TRUE(runtime.supportsDimensionReads());
    EXPECT_EQ(runtime.readLocalDimensionId(), -1);
    EXPECT_FALSE(runtime.isDimensionTransitionScreenVisible());

    runtime.localDimensionId                 = 2;
    runtime.dimensionTransitionScreenVisible = true;
    EXPECT_EQ(runtime.readLocalDimensionId(), 2);
    EXPECT_TRUE(runtime.isDimensionTransitionScreenVisible());
}

TEST(GameRuntimeReplaySupportTest, MemoryAudioCapabilityTracksRuntime) {
    fakes::FakeGameRuntime                 runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    runtime.caps.memoryAudio = false;
    EXPECT_FALSE(backend.capabilities().supportsMemoryAudio);
    runtime.caps.memoryAudio = true;
    EXPECT_TRUE(backend.capabilities().supportsMemoryAudio);
}

TEST(GameRuntimeReplaySupportTest, MemorySoundForwardsPayloadAndAttenuatesFromRecorder) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.memoryAudio = true;
    runtime.base.livePose.valid   = true;
    runtime.base.worldEntities.push_back({.x = 17.0f, .y = runtime.base.livePose.y, .recorder = true});
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::vector<uint8_t> const             blob{1, 0, 2};
    ports::ReplayMemorySoundEvent const    event{
           .soundName            = "voice",
           .contentHash          = 42,
           .minDistance          = 2.0f,
           .maxDistance          = 16.0f,
           .volume               = 0.8f,
           .pitch                = 1.25f,
           .useLegacyMaxDistance = true,
           .isTTS                = true,
           .blob                 = &blob,
    };
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    auto const& request = runtime.memorySounds.front();
    EXPECT_EQ(request.soundName, event.soundName);
    EXPECT_EQ(request.contentHash, event.contentHash);
    EXPECT_EQ(request.data, blob.data());
    EXPECT_EQ(request.size, blob.size());
    EXPECT_FALSE(request.is3D);
    EXPECT_EQ(request.minDistance, event.minDistance);
    EXPECT_EQ(request.maxDistance, event.maxDistance);
    EXPECT_NEAR(request.volume, 0.2f, 0.00001f);
    EXPECT_EQ(request.pitch, event.pitch);
    EXPECT_TRUE(request.useLegacyMaxDistance);
    EXPECT_TRUE(request.isTTS);

    backend.leaveReplayWorld();
    EXPECT_EQ(runtime.memoryCacheClears, 1);
}

TEST(GameRuntimeReplaySupportTest, MemorySoundSkipsBulkSeekAndSubthresholdEffectiveVolume) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.memoryAudio = true;
    runtime.base.livePose.valid   = true;
    runtime.base.worldEntities.push_back({.x = 17.0f, .y = runtime.base.livePose.y, .recorder = true});
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::vector<uint8_t> const             blob{1};
    ports::ReplayMemorySoundEvent          event{.soundName = "voice", .blob = &blob};
    backend.setBulkSeekMode(true);
    backend.onMemorySound(event);
    EXPECT_TRUE(runtime.memorySounds.empty());
    backend.setBulkSeekMode(false);
    event.volume = 0.019f;
    backend.onMemorySound(event);
    EXPECT_TRUE(runtime.memorySounds.empty());
    event.volume = 0.02f;
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    EXPECT_EQ(runtime.memorySounds.front().volume, 0.005f);
}

TEST(GameRuntimeReplaySupportTest, EnterLeaveAndDestroyToggleWorldEnvActive) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.worldLaunch = false;
    runtime.base.inWorld          = false;

    core::replay::ReplayWorldSpec spec;
    spec.levelName = "world-env-lifecycle";

    {
        core::replay::GameRuntimeReplayBackend backend(runtime);
        std::string                            err;
        EXPECT_FALSE(backend.enterReplayWorld(spec, &err));
        EXPECT_TRUE(runtime.worldEnvActiveCalls.empty());

        runtime.base.inWorld = true;
        ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
        ASSERT_EQ(runtime.worldEnvActiveCalls.size(), 1u);
        EXPECT_TRUE(runtime.worldEnvActiveCalls[0]);

        backend.leaveReplayWorld();
        ASSERT_EQ(runtime.worldEnvActiveCalls.size(), 2u);
        EXPECT_FALSE(runtime.worldEnvActiveCalls[1]);
    }

    ASSERT_EQ(runtime.worldEnvActiveCalls.size(), 3u);
    EXPECT_FALSE(runtime.worldEnvActiveCalls[2]);
}

TEST(GameRuntimeReplaySupportTest, OverridesAndSetTimeForwardVisualWorldEnvToRuntime) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.worldLaunch = false;
    runtime.base.inWorld          = true;

    core::replay::GameRuntimeReplayBackend backend(runtime);
    core::replay::ReplayWorldSpec          spec;
    spec.levelName = "world-env-publish";
    std::string err;
    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));

    backend.setTimeOfDayOverride(6000.5);
    ASSERT_FALSE(runtime.publishedTimeOverrides.empty());
    ASSERT_TRUE(runtime.publishedTimeOverrides.back().has_value());
    EXPECT_DOUBLE_EQ(*runtime.publishedTimeOverrides.back(), 6000.5);

    backend.setWeatherOverride(core::replay::ReplayWeatherMode::Thunder);
    ASSERT_FALSE(runtime.publishedWeatherOverrides.empty());
    EXPECT_EQ(runtime.publishedWeatherOverrides.back(), core::replay::ReplayWeatherMode::Thunder);

    backend.applyGamePacket(core::protocol::PacketIds::SetTime, encodeSetTimePayload(1000));
    backend.onTickAdvanced(1, /*bulkSeek=*/false);

    ASSERT_FALSE(runtime.publishedTimeStates.empty());
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1001);
    EXPECT_TRUE(runtime.publishedTimeStates.back().daylightRunning);
    EXPECT_FLOAT_EQ(runtime.publishedTimeStates.back().partialTick, 0.0f);

    ASSERT_FALSE(runtime.base.daylightStoppedCalls.empty());
    EXPECT_FALSE(runtime.base.daylightStoppedCalls.back());

    backend.setTimeOfDayOverride(std::nullopt);
    ASSERT_FALSE(runtime.publishedTimeOverrides.empty());
    EXPECT_FALSE(runtime.publishedTimeOverrides.back().has_value());

    backend.setWeatherOverride(core::replay::ReplayWeatherMode::Recorded);
    ASSERT_FALSE(runtime.publishedWeatherOverrides.empty());
    EXPECT_EQ(runtime.publishedWeatherOverrides.back(), core::replay::ReplayWeatherMode::Recorded);
}

} // namespace
} // namespace playback::testing

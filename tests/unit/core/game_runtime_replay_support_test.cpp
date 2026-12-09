#include "playback/ports/IGameRuntime.h"
#include "testing/fakes/fake_game_runtime.h"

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

} // namespace
} // namespace playback::testing

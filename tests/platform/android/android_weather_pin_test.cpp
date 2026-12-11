// The weather pin and the time-manager guard chase raw pointers. These cases build the fake
// Level / Dimension / Weather memory the production functions read, so the host test never needs
// the game. Fog is a sentinel the pin must leave alone: the renderer rewrites it every frame.

#include "playback/platform/android/runtime/AndroidWeatherPin.h"

#include "testing/test_framework.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace playback::platform::android {
namespace {

// 1.26.66.1 field offsets the anchors resolve. Passed in, not read from the anchor table, so the
// test stays a pure memory chase.
constexpr int32_t kTimeManagerOff     = 0x768;
constexpr int32_t kWeatherOff         = 0x1b8;
constexpr int32_t kRainTargetOff      = 0x3c;
constexpr int32_t kLightningTargetOff = 0x48;
constexpr int32_t kFogSentinelOff     = 0x54;
constexpr float   kFogSentinel        = 0.125f;

struct SetTimeProbe {
    int     calls = 0;
    void*   level = nullptr;
    int32_t ticks = 0;
};

SetTimeProbe* gSetTimeProbe = nullptr;

void countingSetTime(void* level, int32_t ticks) {
    gSetTimeProbe->calls += 1;
    gSetTimeProbe->level  = level;
    gSetTimeProbe->ticks  = ticks;
}

// Applies setTime only when the manager is present, the same guard the runtime uses.
void applyTimeIfReady(void* level, int32_t timeManagerOff, int32_t ticks, SetTimeFn setTime) {
    if (!timeManagerReady(level, timeManagerOff)) return;
    setTime(level, ticks);
}

struct LevelMemory {
    alignas(8) std::array<uint8_t, 0x800> bytes{};

    void setManager(void* manager) { std::memcpy(bytes.data() + kTimeManagerOff, &manager, sizeof(manager)); }
};

struct WeatherMemory {
    alignas(4) std::array<uint8_t, 0x80> bytes{};

    void setFog(float fog) { std::memcpy(bytes.data() + kFogSentinelOff, &fog, sizeof(fog)); }

    [[nodiscard]] float at(int32_t off) const {
        float value = 0.0f;
        std::memcpy(&value, bytes.data() + off, sizeof(value));
        return value;
    }
};

struct DimensionMemory {
    alignas(8) std::array<uint8_t, 0x200> bytes{};

    void setWeather(void* weather) { std::memcpy(bytes.data() + kWeatherOff, &weather, sizeof(weather)); }
};

struct GetDimensionProbe {
    DimensionMemory* dimension = nullptr;
    int              calls     = 0;
    void*            level     = nullptr;
    int32_t          type      = -1;
};

GetDimensionProbe* gGetDimensionProbe = nullptr;

void fakeGetDimension(void* sret, void* level, int32_t dimensionType) {
    gGetDimensionProbe->calls += 1;
    gGetDimensionProbe->level  = level;
    gGetDimensionProbe->type   = dimensionType;
    void* object               = gGetDimensionProbe->dimension != nullptr
                                   ? static_cast<void*>(gGetDimensionProbe->dimension->bytes.data())
                                   : nullptr;
    std::memcpy(sret, &object, sizeof(object));
}

struct ProbeGuard {
    explicit ProbeGuard(GetDimensionProbe& probe) noexcept { gGetDimensionProbe = &probe; }
    ~ProbeGuard() noexcept { gGetDimensionProbe = nullptr; }
    ProbeGuard(ProbeGuard const&)            = delete;
    ProbeGuard& operator=(ProbeGuard const&) = delete;
};

struct SetTimeGuard {
    explicit SetTimeGuard(SetTimeProbe& probe) noexcept { gSetTimeProbe = &probe; }
    ~SetTimeGuard() noexcept { gSetTimeProbe = nullptr; }
    SetTimeGuard(SetTimeGuard const&)            = delete;
    SetTimeGuard& operator=(SetTimeGuard const&) = delete;
};

TEST(AndroidWeatherPinTest, NullTimeManagerSkipsSetTime) {
    LevelMemory  level;
    SetTimeProbe probe;
    SetTimeGuard guard(probe);
    level.setManager(nullptr);
    applyTimeIfReady(level.bytes.data(), kTimeManagerOff, 12000, &countingSetTime);
    EXPECT_EQ(probe.calls, 0);
}

TEST(AndroidWeatherPinTest, UnresolvedTimeManagerOffsetSkipsSetTime) {
    LevelMemory  level;
    int          manager = 1;
    SetTimeProbe probe;
    SetTimeGuard guard(probe);
    level.setManager(&manager);
    applyTimeIfReady(level.bytes.data(), -1, 12000, &countingSetTime);
    EXPECT_EQ(probe.calls, 0);
}

TEST(AndroidWeatherPinTest, NullLevelSkipsSetTime) {
    SetTimeProbe probe;
    SetTimeGuard guard(probe);
    applyTimeIfReady(nullptr, kTimeManagerOff, 12000, &countingSetTime);
    EXPECT_EQ(probe.calls, 0);
}

TEST(AndroidWeatherPinTest, PresentTimeManagerCallsSetTime) {
    LevelMemory  level;
    int          manager = 1;
    SetTimeProbe probe;
    SetTimeGuard guard(probe);
    level.setManager(&manager);
    applyTimeIfReady(level.bytes.data(), kTimeManagerOff, 18000, &countingSetTime);
    EXPECT_EQ(probe.calls, 1);
    EXPECT_EQ(probe.level, static_cast<void*>(level.bytes.data()));
    EXPECT_EQ(probe.ticks, 18000);
}

TEST(AndroidWeatherPinTest, WeatherPinWritesOnlyRainAndLightning) {
    WeatherMemory     weather;
    DimensionMemory   dimension;
    GetDimensionProbe probe;
    ProbeGuard        guard(probe);
    weather.setFog(kFogSentinel);
    dimension.setWeather(weather.bytes.data());
    probe.dimension = &dimension;
    LevelMemory                                   level;
    alignas(8) std::array<uint8_t, kWeakRefBytes> sret{};

    pinOverworldWeather(
        level.bytes.data(),
        &fakeGetDimension,
        sret.data(),
        kWeatherOff,
        kRainTargetOff,
        kLightningTargetOff,
        0.75f,
        1.0f
    );

    EXPECT_EQ(probe.calls, 1);
    EXPECT_EQ(probe.level, static_cast<void*>(level.bytes.data()));
    EXPECT_EQ(probe.type, kOverworldDimensionType);
    EXPECT_EQ(weather.at(kRainTargetOff), 0.75f);
    EXPECT_EQ(weather.at(kLightningTargetOff), 1.0f);
    EXPECT_EQ(weather.at(kFogSentinelOff), kFogSentinel);
}

TEST(AndroidWeatherPinTest, NullWeatherIsANoOp) {
    WeatherMemory     weather;
    DimensionMemory   dimension;
    GetDimensionProbe probe;
    ProbeGuard        guard(probe);
    weather.setFog(kFogSentinel);
    dimension.setWeather(nullptr);
    probe.dimension = &dimension;
    LevelMemory                                   level;
    alignas(8) std::array<uint8_t, kWeakRefBytes> sret{};

    pinOverworldWeather(
        level.bytes.data(),
        &fakeGetDimension,
        sret.data(),
        kWeatherOff,
        kRainTargetOff,
        kLightningTargetOff,
        1.0f,
        1.0f
    );

    EXPECT_EQ(probe.calls, 1);
    EXPECT_EQ(weather.at(kRainTargetOff), 0.0f);
    EXPECT_EQ(weather.at(kLightningTargetOff), 0.0f);
    EXPECT_EQ(weather.at(kFogSentinelOff), kFogSentinel);
}

TEST(AndroidWeatherPinTest, NullDimensionIsANoOp) {
    GetDimensionProbe probe;
    ProbeGuard        guard(probe);
    probe.dimension = nullptr;
    LevelMemory                                   level;
    alignas(8) std::array<uint8_t, kWeakRefBytes> sret{};

    pinOverworldWeather(
        level.bytes.data(),
        &fakeGetDimension,
        sret.data(),
        kWeatherOff,
        kRainTargetOff,
        kLightningTargetOff,
        1.0f,
        0.5f
    );

    EXPECT_EQ(probe.calls, 1);
    void* dimension = nullptr;
    std::memcpy(&dimension, sret.data(), sizeof(dimension));
    EXPECT_EQ(dimension, nullptr);
}

TEST(AndroidWeatherPinTest, UnresolvedWeatherOffsetIsANoOp) {
    WeatherMemory     weather;
    DimensionMemory   dimension;
    GetDimensionProbe probe;
    ProbeGuard        guard(probe);
    weather.setFog(kFogSentinel);
    dimension.setWeather(weather.bytes.data());
    probe.dimension = &dimension;
    LevelMemory                                   level;
    alignas(8) std::array<uint8_t, kWeakRefBytes> sret{};

    pinOverworldWeather(
        level.bytes.data(),
        &fakeGetDimension,
        sret.data(),
        -1,
        kRainTargetOff,
        kLightningTargetOff,
        1.0f,
        0.5f
    );

    EXPECT_EQ(weather.at(kRainTargetOff), 0.0f);
    EXPECT_EQ(weather.at(kLightningTargetOff), 0.0f);
    EXPECT_EQ(weather.at(kFogSentinelOff), kFogSentinel);
}

TEST(AndroidWeatherPinTest, MissingGetterIsANoOp) {
    LevelMemory                                   level;
    alignas(8) std::array<uint8_t, kWeakRefBytes> sret{};
    sret[0] = 0x11;

    pinOverworldWeather(
        level.bytes.data(),
        nullptr,
        sret.data(),
        kWeatherOff,
        kRainTargetOff,
        kLightningTargetOff,
        1.0f,
        0.5f
    );

    EXPECT_EQ(sret[0], 0x11);
}

} // namespace
} // namespace playback::platform::android

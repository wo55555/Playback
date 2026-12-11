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
constexpr int32_t kClockCtrlOff       = 0x10;
constexpr int32_t kClockRegistryOff   = 0x18;
constexpr int32_t kKeysOff            = 0x20;
constexpr int32_t kValuesOff          = 0x38;
constexpr int32_t kStoppedFlagOff     = 0x24;
constexpr int32_t kDragonFightOff     = 0x1e0;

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

struct ControlBlockMemory {
    alignas(8) std::array<uint8_t, 0x10> bytes{};

    void setAlive(bool alive) { bytes[0x08] = alive ? 1u : 0u; }
};

struct WorldClockMemory {
    alignas(8) std::array<uint8_t, 0x40> bytes{};

    [[nodiscard]] uint8_t stoppedFlag() const { return bytes[kStoppedFlagOff]; }
};

struct alignas(8) OwnerPtrEntry {
    void* ctrl = nullptr;
    void* ptr  = nullptr;
};

static_assert(sizeof(OwnerPtrEntry) == 16);

struct RegistryMemory {
    alignas(8) std::array<uint8_t, 0x60> bytes{};

    void setKeys(void const* begin, void const* end) {
        std::memcpy(bytes.data() + kKeysOff, &begin, sizeof(begin));
        std::memcpy(bytes.data() + kKeysOff + sizeof(void*), &end, sizeof(end));
    }

    void setValues(void const* begin, void const* end) {
        std::memcpy(bytes.data() + kValuesOff, &begin, sizeof(begin));
        std::memcpy(bytes.data() + kValuesOff + sizeof(void*), &end, sizeof(end));
    }
};

struct TimeManagerMemory {
    alignas(8) std::array<uint8_t, 0x40> bytes{};

    void setClockCtrl(void* ctrl) { std::memcpy(bytes.data() + kClockCtrlOff, &ctrl, sizeof(ctrl)); }

    void setClockRegistry(void* reg) { std::memcpy(bytes.data() + kClockRegistryOff, &reg, sizeof(reg)); }
};

struct EndDimensionMemory {
    alignas(8) std::array<uint8_t, 0x200> bytes{};

    void setDragonFight(void* fight) { std::memcpy(bytes.data() + kDragonFightOff, &fight, sizeof(fight)); }

    [[nodiscard]] void* dragonFight() const {
        void* fight = nullptr;
        std::memcpy(&fight, bytes.data() + kDragonFightOff, sizeof(fight));
        return fight;
    }
};

struct SetClockStoppedProbe {
    int   calls   = 0;
    void* clock   = nullptr;
    bool  stopped = false;
};

SetClockStoppedProbe* gSetClockStoppedProbe = nullptr;

void countingSetClockStopped(void* clock, bool stopped) {
    gSetClockStoppedProbe->calls   += 1;
    gSetClockStoppedProbe->clock    = clock;
    gSetClockStoppedProbe->stopped  = stopped;
}

struct SetClockStoppedGuard {
    explicit SetClockStoppedGuard(SetClockStoppedProbe& probe) noexcept { gSetClockStoppedProbe = &probe; }
    ~SetClockStoppedGuard() noexcept { gSetClockStoppedProbe = nullptr; }
    SetClockStoppedGuard(SetClockStoppedGuard const&)            = delete;
    SetClockStoppedGuard& operator=(SetClockStoppedGuard const&) = delete;
};

struct WorldClockFixture {
    LevelMemory             level;
    TimeManagerMemory       manager;
    ControlBlockMemory      managerCtrl;
    RegistryMemory          registry;
    std::array<uint64_t, 3> keys{
        kOverworldClockHash - 0x100u,
        kOverworldClockHash,
        kOverworldClockHash + 0x100u,
    };
    std::array<ControlBlockMemory, 3> entryCtrls;
    std::array<WorldClockMemory, 3>   clocks;
    std::array<OwnerPtrEntry, 3>      values;

    WorldClockFixture() {
        managerCtrl.setAlive(true);
        for (size_t i = 0; i < 3; ++i) {
            entryCtrls[i].setAlive(true);
            values[i].ctrl = entryCtrls[i].bytes.data();
            values[i].ptr  = clocks[i].bytes.data();
        }
        registry.setKeys(keys.data(), keys.data() + keys.size());
        registry.setValues(values.data(), values.data() + values.size());
        manager.setClockCtrl(managerCtrl.bytes.data());
        manager.setClockRegistry(registry.bytes.data());
        level.setManager(manager.bytes.data());
    }
};

TEST(AndroidWeatherPinTest, DaylightCycleStoppedWritesFlagInMultiEntryMap) {
    WorldClockFixture fixture;

    EXPECT_TRUE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_EQ(fixture.clocks[0].stoppedFlag(), 0u);
    EXPECT_EQ(fixture.clocks[1].stoppedFlag(), 1u);
    EXPECT_EQ(fixture.clocks[2].stoppedFlag(), 0u);

    EXPECT_TRUE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        false
    ));
    EXPECT_EQ(fixture.clocks[1].stoppedFlag(), 0u);
}

TEST(AndroidWeatherPinTest, DaylightCycleStoppedInvokesCallbackWhenProvided) {
    WorldClockFixture    fixture;
    SetClockStoppedProbe probe;
    SetClockStoppedGuard guard(probe);

    EXPECT_TRUE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        -1,
        &countingSetClockStopped,
        true
    ));
    EXPECT_EQ(probe.calls, 1);
    EXPECT_EQ(probe.clock, static_cast<void*>(fixture.clocks[1].bytes.data()));
    EXPECT_TRUE(probe.stopped);
    EXPECT_EQ(fixture.clocks[1].stoppedFlag(), 0u);

    EXPECT_TRUE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        &countingSetClockStopped,
        false
    ));
    EXPECT_EQ(probe.calls, 2);
    EXPECT_FALSE(probe.stopped);
}

TEST(AndroidWeatherPinTest, DaylightCycleStoppedRejectsDeadManagerControlBlock) {
    WorldClockFixture fixture;
    fixture.managerCtrl.setAlive(false);

    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_EQ(fixture.clocks[1].stoppedFlag(), 0u);

    // Negative clockCtrlOff skips the manager control-block check.
    EXPECT_TRUE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        -1,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_EQ(fixture.clocks[1].stoppedFlag(), 1u);
}

TEST(AndroidWeatherPinTest, DaylightCycleStoppedRejectsDeadEntryControlBlock) {
    WorldClockFixture fixture;
    fixture.entryCtrls[1].setAlive(false);

    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_EQ(fixture.clocks[1].stoppedFlag(), 0u);
}

TEST(AndroidWeatherPinTest, DaylightCycleStoppedRejectsMissingHashKey) {
    WorldClockFixture fixture;
    fixture.keys = {
        kOverworldClockHash - 0x200u,
        kOverworldClockHash - 0x100u,
        kOverworldClockHash + 0x100u,
    };

    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
}

TEST(AndroidWeatherPinTest, DaylightCycleStoppedRejectsMismatchedVectorSizes) {
    WorldClockFixture fixture;
    fixture.registry.setValues(fixture.values.data(), fixture.values.data() + 2);
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));

    // Empty key span is rejected.
    fixture.registry.setValues(fixture.values.data(), fixture.values.data() + 3);
    fixture.registry.setKeys(fixture.keys.data(), fixture.keys.data());
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));

    // Unaligned key byte span (not divisible by 8) is rejected.
    auto const* const keysBytes = reinterpret_cast<uint8_t const*>(fixture.keys.data());
    fixture.registry.setKeys(keysBytes, keysBytes + 4);
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
}

TEST(AndroidWeatherPinTest, DaylightCycleStoppedRejectsNullPointersAndNegativeOffsets) {
    WorldClockFixture fixture;

    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        nullptr,
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        -1,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        -1,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        -1,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        -1,
        kStoppedFlagOff,
        nullptr,
        true
    ));
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        -1,
        nullptr,
        true
    ));

    fixture.values[1].ptr = nullptr;
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));

    fixture.manager.setClockRegistry(nullptr);
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));

    fixture.level.setManager(nullptr);
    EXPECT_FALSE(setDaylightCycleStoppedInLevel(
        fixture.level.bytes.data(),
        kTimeManagerOff,
        kClockCtrlOff,
        kClockRegistryOff,
        kKeysOff,
        kValuesOff,
        kStoppedFlagOff,
        nullptr,
        true
    ));
}

TEST(AndroidWeatherPinTest, ScopedDragonFightSuppressorClearsAndRestoresPointer) {
    EndDimensionMemory dimension;
    int                fakeFight = 42;
    dimension.setDragonFight(&fakeFight);

    {
        ScopedDragonFightSuppressor suppressor(dimension.bytes.data(), kDragonFightOff);
        EXPECT_TRUE(suppressor.active());
        EXPECT_EQ(suppressor.saved(), static_cast<void*>(&fakeFight));
        EXPECT_EQ(dimension.dragonFight(), nullptr);
    }

    EXPECT_EQ(dimension.dragonFight(), static_cast<void*>(&fakeFight));
}

TEST(AndroidWeatherPinTest, ScopedDragonFightSuppressorNoOpsOnNullOrNegativeOffset) {
    {
        ScopedDragonFightSuppressor suppressor(nullptr, kDragonFightOff);
        EXPECT_FALSE(suppressor.active());
        EXPECT_EQ(suppressor.saved(), nullptr);
    }

    EndDimensionMemory dimension;
    int                fakeFight = 7;
    dimension.setDragonFight(&fakeFight);
    {
        ScopedDragonFightSuppressor suppressor(dimension.bytes.data(), -1);
        EXPECT_FALSE(suppressor.active());
        EXPECT_EQ(suppressor.saved(), nullptr);
        EXPECT_EQ(dimension.dragonFight(), static_cast<void*>(&fakeFight));
    }
    EXPECT_EQ(dimension.dragonFight(), static_cast<void*>(&fakeFight));
}

} // namespace
} // namespace playback::platform::android

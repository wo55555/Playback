#pragma once

// Pointer chase for the 1.26.66.1 weather pin and the time-manager readiness check.
//
// Level::setTime (ClientLevel vtable slot 134) dereferences the time-manager pointer at
// ClientLevel+levelTimeManagerOff and is not null-safe, so a null manager (or an unresolved
// offset) must skip the call. ClientLevel::getDimension (vtable slot 6) returns a
// WeakRef<Dimension> by sret (16 bytes: object pointer, then the control block). The weather
// pointer sits at Dimension+dimensionWeatherOff. Only the rain target and the lightning target
// are written: the renderer rewrites the fog float every frame, so writing it fights the game.
//
// The functions take raw memory and the offsets, so a host test can build fake structs and never
// link the game. A null pointer or an offset of -1 is a no-op.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace playback::platform::android {

// 16-byte sret of ClientLevel::getDimension. The object pointer is the first word; the second is
// the weak control block, which the pin never touches (no retain, no release).
inline constexpr size_t kWeakRefBytes = 16;

// Overworld DimensionType. getDimension takes it in w1.
inline constexpr int32_t kOverworldDimensionType = 0;

// getDimension(Level*, DimensionType) -> WeakRef<Dimension> written to the sret buffer.
using GetDimensionFn = void (*)(void* sret, void* level, int32_t dimensionType);

// Level::setTime(int). The caller has already checked the time-manager pointer.
using SetTimeFn = void (*)(void* level, int32_t ticks);

// True when setTime may be called. A null level, an unresolved offset, or a null manager all skip.
[[nodiscard]] inline bool timeManagerReady(void const* level, int32_t timeManagerOff) noexcept {
    if (level == nullptr || timeManagerOff < 0) return false;
    void* manager = nullptr;
    std::memcpy(&manager, static_cast<uint8_t const*>(level) + static_cast<size_t>(timeManagerOff), sizeof(manager));
    return manager != nullptr;
}

// Writes the rain and lightning targets and nothing else. Returns false (and writes nothing) when
// the dimension, the weather pointer, or either target offset is missing.
[[nodiscard]] inline bool pinWeatherTargets(
    void*   dimension,
    int32_t weatherOff,
    int32_t rainTargetOff,
    int32_t lightningTargetOff,
    float   rain,
    float   lightning
) noexcept {
    if (dimension == nullptr || weatherOff < 0 || rainTargetOff < 0 || lightningTargetOff < 0) return false;
    void* weather = nullptr;
    std::memcpy(&weather, static_cast<uint8_t*>(dimension) + static_cast<size_t>(weatherOff), sizeof(weather));
    if (weather == nullptr) return false;
    auto* const bytes = static_cast<uint8_t*>(weather);
    std::memcpy(bytes + static_cast<size_t>(rainTargetOff), &rain, sizeof(rain));
    std::memcpy(bytes + static_cast<size_t>(lightningTargetOff), &lightning, sizeof(lightning));
    return true;
}

// Calls getDimension for the overworld and pins its weather. A null level, a missing getter, or a
// null dimension is a no-op. The sret buffer is caller-owned; its control-block word is ignored.
inline void pinOverworldWeather(
    void*          level,
    GetDimensionFn getDimension,
    void*          sret,
    int32_t        weatherOff,
    int32_t        rainTargetOff,
    int32_t        lightningTargetOff,
    float          rain,
    float          lightning
) noexcept {
    if (level == nullptr || getDimension == nullptr || sret == nullptr) return;
    std::memset(sret, 0, kWeakRefBytes);
    getDimension(sret, level, kOverworldDimensionType);
    void* dimension = nullptr;
    std::memcpy(&dimension, sret, sizeof(dimension));
    (void)pinWeatherTargets(dimension, weatherOff, rainTargetOff, lightningTargetOff, rain, lightning);
}

} // namespace playback::platform::android

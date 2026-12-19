#pragma once

// Pointer chases for the 1.26.66.1 weather pin, time-manager readiness check, WorldClock daylight
// cycle toggle, and EndDragon fight suppression.
//
// Level::setTime (ClientLevel vtable slot 134) dereferences the time-manager pointer at
// ClientLevel+levelTimeManagerOff and is not null-safe, so a null manager (or an unresolved
// offset) must skip the call. ClientLevel::getDimension (pure lookup vtable slot 7) returns a
// WeakRef<Dimension> by sret (16 bytes: object pointer, then the control block). The weather
// pointer sits at Dimension+dimensionWeatherOff. Only the rain target and the lightning target
// are written: the renderer rewrites the fog float every frame, so writing it fights the game.
//
// The functions take raw memory and the offsets, so a host test can build fake structs and never
// link the game. A null pointer or an offset of -1 is a no-op.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace playback::platform::android {

// 16-byte sret of ClientLevel::getDimension. The object pointer is the first word; the second is
// the weak control block, which the pin never touches (no retain, no release).
inline constexpr size_t kWeakRefBytes = 16;

// Non-trivially destructible 16-byte struct so AAPCS64 passes the caller buffer in x8 (sret)
// instead of packing into x0/x1. The destructor is intentionally a no-op because the pin never
// retains or releases the weak control block.
struct WeakRefSret {
    void* ptr{nullptr};
    void* cntrl{nullptr};
    WeakRefSret() noexcept                          = default;
    WeakRefSret(WeakRefSret const&) noexcept        = default;
    WeakRefSret(WeakRefSret&&) noexcept             = default;
    WeakRefSret& operator=(WeakRefSret const&) noexcept = default;
    WeakRefSret& operator=(WeakRefSret&&) noexcept  = default;
    ~WeakRefSret() noexcept {}
};

static_assert(sizeof(WeakRefSret) == kWeakRefBytes);
static_assert(!std::is_trivially_destructible_v<WeakRefSret>);

// Overworld DimensionType. getDimension takes it in w1 (with x0=level, x8=sret).
inline constexpr int32_t kOverworldDimensionType = 0;

// getDimension(Level*, DimensionType) -> WeakRef<Dimension> returned via x8 sret.
using GetDimensionFn = WeakRefSret (*)(void* level, int32_t dimensionType);

// Level::setTime(int). The caller has already checked the time-manager pointer.
using SetTimeFn = void (*)(void* level, int32_t ticks);

// FNV/HashedString key for the Overworld WorldClock in WorldClockRegistry's flat_map.
inline constexpr uint64_t kOverworldClockHash = 0x63d7ede73c38f916ULL;

// WorldClock::setStopped(bool) or equivalent setter taking (WorldClock*, bool).
using SetWorldClockStoppedFn = void (*)(void* worldClock, bool stopped);

namespace detail {

inline void* readPtrAt(void const* base, size_t off) noexcept {
    void* value = nullptr;
    std::memcpy(&value, static_cast<uint8_t const*>(base) + off, sizeof(value));
    return value;
}

[[nodiscard]] inline bool isControlBlockAlive(void const* ctrl) noexcept {
    if (ctrl == nullptr) return true;
    void const* const alivePtr = readPtrAt(ctrl, 0x08u);
    if (alivePtr == nullptr) return false;
    uint8_t flags = 0;
    std::memcpy(&flags, alivePtr, sizeof(flags));
    return (flags & 1u) != 0u;
}

} // namespace detail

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
// null dimension is a no-op.
inline void pinOverworldWeather(
    void*          level,
    GetDimensionFn getDimension,
    int32_t        weatherOff,
    int32_t        rainTargetOff,
    int32_t        lightningTargetOff,
    float          rain,
    float          lightning
) noexcept {
    if (level == nullptr || getDimension == nullptr) return;
    WeakRefSret const ref = getDimension(level, kOverworldDimensionType);
    (void)pinWeatherTargets(ref.ptr, weatherOff, rainTargetOff, lightningTargetOff, rain, lightning);
}

// Locates the Overworld WorldClock inside ClientLevel -> TickTimeManagerClient -> WorldClockRegistry
// and toggles its stopped state, either through setStoppedFn or by writing stoppedFlagOff directly.
// Returns false without dereferencing on any null pointer, negative required offset, invalid vector
// span, dead control block, or missing key.
[[nodiscard]] inline bool setDaylightCycleStoppedInLevel(
    void*                  level,
    int32_t                timeManagerOff,
    int32_t                clockCtrlOff,
    int32_t                clockRegistryOff,
    int32_t                keysOff,
    int32_t                valuesOff,
    int32_t                stoppedFlagOff,
    SetWorldClockStoppedFn setStoppedFn,
    bool                   stopped
) noexcept {
    if (level == nullptr || timeManagerOff < 0 || clockRegistryOff < 0 || keysOff < 0 || valuesOff < 0) return false;
    if (setStoppedFn == nullptr && stoppedFlagOff < 0) return false;

    void* const mgr = detail::readPtrAt(level, static_cast<size_t>(timeManagerOff));
    if (mgr == nullptr) return false;

    if (clockCtrlOff >= 0) {
        void* const ctrl = detail::readPtrAt(mgr, static_cast<size_t>(clockCtrlOff));
        if (!detail::isControlBlockAlive(ctrl)) return false;
    }

    void* const reg = detail::readPtrAt(mgr, static_cast<size_t>(clockRegistryOff));
    if (reg == nullptr) return false;

    void* const keysBegin = detail::readPtrAt(reg, static_cast<size_t>(keysOff));
    void* const keysEnd   = detail::readPtrAt(reg, static_cast<size_t>(keysOff) + sizeof(void*));
    if (keysBegin == nullptr || keysEnd == nullptr) return false;

    auto const keysBeginAddr = reinterpret_cast<uintptr_t>(keysBegin);
    auto const keysEndAddr   = reinterpret_cast<uintptr_t>(keysEnd);
    if (keysEndAddr <= keysBeginAddr) return false;

    uintptr_t const keysBytes = keysEndAddr - keysBeginAddr;
    if ((keysBytes % sizeof(uint64_t)) != 0) return false;

    size_t const keyCount = static_cast<size_t>(keysBytes / sizeof(uint64_t));
    if (keyCount > 4096) return false;

    void* const valsBegin = detail::readPtrAt(reg, static_cast<size_t>(valuesOff));
    void* const valsEnd   = detail::readPtrAt(reg, static_cast<size_t>(valuesOff) + sizeof(void*));
    if (valsBegin == nullptr || valsEnd == nullptr) return false;

    auto const valsBeginAddr = reinterpret_cast<uintptr_t>(valsBegin);
    auto const valsEndAddr   = reinterpret_cast<uintptr_t>(valsEnd);
    if (valsEndAddr <= valsBeginAddr) return false;

    constexpr size_t kOwnerPtrBytes = 16;
    uintptr_t const  valsBytes      = valsEndAddr - valsBeginAddr;
    if ((valsBytes % kOwnerPtrBytes) != 0) return false;

    size_t const valCount = static_cast<size_t>(valsBytes / kOwnerPtrBytes);
    if (valCount < keyCount) return false;

    auto const* const keysPtr = static_cast<uint8_t const*>(keysBegin);
    size_t            lo      = 0;
    size_t            hi      = keyCount;
    while (lo < hi) {
        size_t const mid = lo + (hi - lo) / 2;
        uint64_t     key = 0;
        std::memcpy(&key, keysPtr + mid * sizeof(uint64_t), sizeof(key));
        if (key < kOverworldClockHash) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo >= keyCount) return false;

    uint64_t foundKey = 0;
    std::memcpy(&foundKey, keysPtr + lo * sizeof(uint64_t), sizeof(foundKey));
    if (foundKey != kOverworldClockHash) return false;

    auto const* const entry     = static_cast<uint8_t const*>(valsBegin) + lo * kOwnerPtrBytes;
    void* const       entryCtrl = detail::readPtrAt(entry, 0);
    if (!detail::isControlBlockAlive(entryCtrl)) return false;

    void* const clock = detail::readPtrAt(entry, 0x08u);
    if (clock == nullptr) return false;

    if (setStoppedFn != nullptr) {
        setStoppedFn(clock, stopped);
        return true;
    }

    uint8_t const flag = stopped ? 1u : 0u;
    std::memcpy(static_cast<uint8_t*>(clock) + static_cast<size_t>(stoppedFlagOff), &flag, sizeof(flag));
    return true;
}

// Temporarily clears EndDimension's mDragonFight pointer on construction and restores it on
// destruction. A null dimension or negative offset is a safe no-op.
class ScopedDragonFightSuppressor {
public:
    ScopedDragonFightSuppressor(void* endDimension, int32_t dragonFightOff) noexcept {
        if (endDimension == nullptr || dragonFightOff < 0) return;
        mSlot = static_cast<uint8_t*>(endDimension) + static_cast<size_t>(dragonFightOff);
        std::memcpy(&mSaved, mSlot, sizeof(mSaved));
        void* const nullPtr = nullptr;
        std::memcpy(mSlot, &nullPtr, sizeof(nullPtr));
    }

    ~ScopedDragonFightSuppressor() noexcept {
        if (mSlot != nullptr) {
            std::memcpy(mSlot, &mSaved, sizeof(mSaved));
        }
    }

    ScopedDragonFightSuppressor(ScopedDragonFightSuppressor const&)            = delete;
    ScopedDragonFightSuppressor& operator=(ScopedDragonFightSuppressor const&) = delete;
    ScopedDragonFightSuppressor(ScopedDragonFightSuppressor&&)                 = delete;
    ScopedDragonFightSuppressor& operator=(ScopedDragonFightSuppressor&&)      = delete;

    [[nodiscard]] bool  active() const noexcept { return mSlot != nullptr; }
    [[nodiscard]] void* saved() const noexcept { return mSaved; }

private:
    uint8_t* mSlot  = nullptr;
    void*    mSaved = nullptr;
};

} // namespace playback::platform::android

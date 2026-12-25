#include "playback/platform/windows/hooks/GuiScaleHooks.h"

#include "playback/platform/windows/game/AdaptiveHook.h"
#include "playback/profiles/ActiveProfile.h"

#include "ll/api/memory/Hook.h"

#if __has_include("mc/client/gui/GuiData.h")
#include "mc/client/gui/GuiData.h"
#else
class GuiData;
class Vec2;
namespace cg::math {
template <typename>
class Rect;
}
#endif

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>

namespace playback::exporting {

namespace {

std::atomic_bool    gHookInstalled{false};
std::atomic<float>  gForcedGuiScale{0.0f};
std::atomic_int64_t gForcedGuiScaleExpiryMs{0};

constexpr int64_t ForcedGuiScaleLifetimeMs = 2000;

[[maybe_unused]] int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[maybe_unused]] float consumeForcedGuiScale() {
    float const forced = gForcedGuiScale.exchange(0.0f);
    if (forced > 0.0f && nowMs() <= gForcedGuiScaleExpiryMs.load(std::memory_order_relaxed)) return forced;
    return 0.0f;
}

template <typename T>
concept Has3ArgCalculateGuiScale = requires(
    T&                             guiData,
    ::Vec2 const&                  totalScreenSize,
    ::Vec2 const&                  safeZone,
    ::cg::math::Rect<float> const& clientViewportModifiers
) {
    { guiData.calculateGuiScale(totalScreenSize, safeZone, clientViewportModifiers) } -> std::same_as<float>;
};

constexpr bool kSupportsGuiScaleHook =
    profiles::kActiveProfile.osName == "windows" && Has3ArgCalculateGuiScale<::GuiData>;

template <typename T = ::GuiData>
struct PlaybackForcedGuiScaleHook : game::MemberHookBase<
                                        PlaybackForcedGuiScaleHook<T>,
                                        T,
                                        ll::memory::HookPriority::Lowest,
                                        float(::Vec2 const&, ::Vec2 const&, ::cg::math::Rect<float> const&)> {
    using Base = game::MemberHookBase<
        PlaybackForcedGuiScaleHook<T>,
        T,
        ll::memory::HookPriority::Lowest,
        float(::Vec2 const&, ::Vec2 const&, ::cg::math::Rect<float> const&)>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::calculateGuiScale; }

    float detour(
        ::Vec2 const&                  totalScreenSize,
        ::Vec2 const&                  safeZone,
        ::cg::math::Rect<float> const& clientViewportModifiers
    ) {
        if (float const forced = consumeForcedGuiScale(); forced > 0.0f) return forced;
        return this->origin(totalScreenSize, safeZone, clientViewportModifiers);
    }
};

template <typename T = ::GuiData>
bool installHook() {
    if constexpr (profiles::kActiveProfile.osName == "windows" && Has3ArgCalculateGuiScale<T>) {
        if (PlaybackForcedGuiScaleHook<T>::hook() != 0) return false;
        gHookInstalled.store(true, std::memory_order_release);
        return true;
    } else {
        return true;
    }
}

template <typename T = ::GuiData>
bool removeHook() {
    if constexpr (profiles::kActiveProfile.osName == "windows" && Has3ArgCalculateGuiScale<T>) {
        if (!PlaybackForcedGuiScaleHook<T>::unhook()) return false;
        clearForcedGuiScale();
        gHookInstalled.store(false, std::memory_order_release);
        return true;
    } else {
        return true;
    }
}

} // namespace

bool hookGuiScale(bool enable) {
    if constexpr (!kSupportsGuiScaleHook) {
        (void)enable;
        return true;
    } else {
        if (enable == gHookInstalled.load(std::memory_order_acquire)) return true;
        if (enable) return installHook();
        return removeHook();
    }
}

void forceGuiScale(float scale) {
    if constexpr (!kSupportsGuiScaleHook) {
        (void)scale;
        return;
    } else {
        if (!(scale > 0.0f)) {
            clearForcedGuiScale();
            return;
        }
        gForcedGuiScaleExpiryMs.store(nowMs() + ForcedGuiScaleLifetimeMs, std::memory_order_relaxed);
        gForcedGuiScale.store(scale, std::memory_order_release);
    }
}

void clearForcedGuiScale() {
    if constexpr (!kSupportsGuiScaleHook) {
        return;
    } else {
        gForcedGuiScale.store(0.0f, std::memory_order_release);
        gForcedGuiScaleExpiryMs.store(0, std::memory_order_relaxed);
    }
}

} // namespace playback::exporting

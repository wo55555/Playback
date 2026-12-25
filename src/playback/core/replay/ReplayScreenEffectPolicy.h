#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct ScreenEffectSample {
    long double  tick{};
    bool         valid{};
    bool         nauseaPresent{};
    bool         nauseaActive{};
    bool         insidePortal{};
    bool         onFire{};
    bool         inBlock{};
    bool         scoping{};
    std::int64_t sampledAtMs{};
};

inline constexpr std::int64_t kScreenEffectSampleMaxAgeMs = 500;

[[nodiscard]] constexpr bool isNauseaEffectActive(bool effectPresent, int duration) noexcept {
    return effectPresent && (duration == -1 || duration > 60);
}

[[nodiscard]] constexpr bool isScreenEffectSampleFresh(
    std::int64_t sampledAtMs,
    std::int64_t nowMs,
    bool         exportExempt
) noexcept {
    return exportExempt || (nowMs >= sampledAtMs && (nowMs - sampledAtMs) <= kScreenEffectSampleMaxAgeMs);
}

[[nodiscard]] constexpr bool shouldRenderSleepVignette(bool following, bool thirdPersonFollow, float viewWeight) noexcept {
    return following && !thirdPersonFollow && viewWeight > 0.0f;
}

[[nodiscard]] constexpr bool
shouldBlockTogglePerspective(bool hooksInstalled, bool following, bool allowNativeCycle = false) noexcept {
    return hooksInstalled && following && !allowNativeCycle;
}

[[nodiscard]] constexpr bool
shouldForceFreeCamFirstPerson(bool controlledCamera, bool following, bool allowFreeCamThirdPerson) noexcept {
    return controlledCamera && !following && !allowFreeCamThirdPerson;
}

[[nodiscard]] constexpr int nextFollowPerspective(int currentPerspective) noexcept {
    switch (currentPerspective) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 0;
    default: return 0;
    }
}

[[nodiscard]] constexpr bool shouldApplyTransparentOverlay(
    bool following,
    bool exportHidden,
    bool thirdPersonFollow
) noexcept {
    return (following || exportHidden) && !thirdPersonFollow;
}

[[nodiscard]] constexpr bool shouldKeepObserverCameraTarget(bool subjectScoping, bool subjectUsingItem) noexcept {
    return subjectScoping || subjectUsingItem;
}

// The caller resolves first-person follow/export eligibility and keeps native effects separately.
[[nodiscard]] constexpr bool shouldRenderSpyglassScope(bool following, bool subjectScoping) noexcept {
    return following && subjectScoping;
}

[[nodiscard]] constexpr float computeSleepVignetteAlpha(float sleepTicks) noexcept {
    return 0.863f * std::clamp(sleepTicks / (5.0f * 20.0f), 0.0f, 1.0f);
}

class PortalDistortionState {
public:
    struct Result {
        float level;
        float portalOverlay;
        float rotation;
    };

    // Nausea remains present during its fade; only an infinite duration or >60 ticks counts as active.
    Result advance(long double tick, bool nauseaPresent, bool nauseaActive, bool insidePortal) noexcept {
        float const nausea = mNausea.step(tick, nauseaActive ? 0.0066667f : -0.05f);
        float const portal = advancePortal(tick, nauseaPresent, insidePortal);
        return {std::max(nausea, portal), portal, static_cast<float>((nauseaPresent ? 7.0L : 20.0L) * tick)};
    }

    // The transparent overlay pass may sample independently. Suppression freezes the portal clock too.
    float advancePortal(long double tick, bool nauseaPresent, bool insidePortal) noexcept {
        if (nauseaPresent) return 0.0f;
        if (mPortal.tick && tick < *mPortal.tick) mPortal = {};
        return mPortal.step(tick, insidePortal ? 0.0125f : -0.05f);
    }

    // Explicit seek, missing subject sample or exit clears both ramps.
    void reset() noexcept { *this = {}; }

private:
    struct Ramp {
        std::optional<long double> tick;
        float                      level{};

        float step(long double now, float rate) noexcept {
            if (tick) {
                float const elapsed = static_cast<float>(std::clamp(now - *tick, 0.0L, 8.0L));
                level               = std::clamp(level + rate * elapsed, 0.0f, 1.0f);
            }
            tick = now;
            return level;
        }
    };

    Ramp mNausea;
    Ramp mPortal;
};

[[nodiscard]] constexpr bool shouldRenderFireOverlay(bool following, bool subjectOnFire) noexcept {
    return following && subjectOnFire;
}

[[nodiscard]] constexpr bool shouldRenderSuffocationOverlay(bool following, bool subjectInBlock) noexcept {
    return following && subjectInBlock;
}

[[nodiscard]] inline float selectReplayFov(bool hasRecordedFov, float recordedFov, float nativeFov) noexcept {
    if (!hasRecordedFov || !std::isfinite(recordedFov) || recordedFov <= 1.0f || recordedFov >= 179.0f) return nativeFov;
    return recordedFov;
}

enum class SkinSource { None, LiveEntity, PlayerListCache };

[[nodiscard]] constexpr SkinSource selectSkinSource(bool hasLiveSkin, bool hasPlayerListSkin) noexcept {
    if (hasLiveSkin) return SkinSource::LiveEntity;
    return hasPlayerListSkin ? SkinSource::PlayerListCache : SkinSource::None;
}

class HeldMapBackfillTracker {
public:
    using MapId = std::optional<std::int64_t>;
    using Hands = std::array<MapId, 2>;

    // Each hand requests its own full packet, even when both hold the same map.
    [[nodiscard]] Hands update(MapId mainHand, MapId offHand) noexcept {
        Hands const current{mainHand, offHand};
        Hands       requests{};
        for (std::size_t hand = 0; hand < current.size(); ++hand) {
            if (current[hand] != mLast[hand]) requests[hand] = current[hand];
        }
        mLast = current;
        return requests;
    }

    void reset() noexcept { mLast = {}; }

private:
    Hands mLast{};
};

} // namespace playback::core::replay

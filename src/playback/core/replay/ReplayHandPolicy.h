#pragma once

#include "playback/core/replay/ReplayActorAnimPolicy.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/game/caps/CameraPresentationCap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace playback::core::replay {

inline constexpr float HandMaxHeightStep = 0.4f;
inline constexpr float HandSwapHeight    = 0.1f;
inline constexpr int   HandOffhandSlot   = 0;

enum class ReplayHandSlotSource : std::uint8_t { Recorded, Local, Remote };

[[nodiscard]] constexpr ReplayHandSlotSource resolveReplayHandSlotSource(bool recorder, bool recorded) noexcept {
    if (recorded) return ReplayHandSlotSource::Recorded;
    return recorder ? ReplayHandSlotSource::Local : ReplayHandSlotSource::Remote;
}

enum class ReplayHandItemSource : std::uint8_t { LocalInventory, ObservedEquipment, RemoteInventory };

[[nodiscard]] constexpr ReplayHandItemSource resolveReplayHandItemSource(bool recorder, bool observed) noexcept {
    if (recorder) return ReplayHandItemSource::LocalInventory;
    return observed ? ReplayHandItemSource::ObservedEquipment : ReplayHandItemSource::RemoteInventory;
}

enum class ReplayHandPacketSource : std::uint8_t { Missing, Primary, OffhandCache };

[[nodiscard]] constexpr ReplayHandPacketSource
resolveReplayHandPacketSource(bool offhand, bool primaryMatches, bool cachedMatches) noexcept {
    if (primaryMatches) return ReplayHandPacketSource::Primary;
    return offhand && cachedMatches ? ReplayHandPacketSource::OffhandCache : ReplayHandPacketSource::Missing;
}

struct ReplayHotbarPlan {
    bool selectionOnly{};
    bool cacheHeld{};
    int  selected{};
};

[[nodiscard]] constexpr ReplayHotbarPlan
evaluateReplayHotbar(bool recorder, std::optional<int> recorded, int remoteSelected) noexcept {
    int const raw = recorded.value_or(remoteSelected);
    return {
        .selectionOnly = recorder,
        .cacheHeld     = !recorder && isValidHotbarSlot(raw),
        .selected      = std::clamp(raw, 0, kHotbarSlotCount - 1),
    };
}

enum class ReplayHotbarItemSource : std::uint8_t { RemoteInventory, EquipmentCache, HeldItem };

[[nodiscard]] constexpr ReplayHotbarItemSource
resolveReplayHotbarItemSource(bool selected, bool remoteEmpty, bool cached) noexcept {
    if (selected) return ReplayHotbarItemSource::HeldItem;
    return remoteEmpty && cached ? ReplayHotbarItemSource::EquipmentCache : ReplayHotbarItemSource::RemoteInventory;
}

struct ReplayHandTickPlan {
    bool         snap{};
    std::int64_t tick{};
    std::int64_t steps{};
    float        partial{};
};

[[nodiscard]] constexpr ReplayHandTickPlan evaluateReplayHandTicks(
    std::int64_t     previous,
    ReplaySampleTime time,
    bool             changed,
    std::int64_t     maxCatchUp
) noexcept {
    constexpr ReplayHandTickPlan invalid{true, -1, 0, 1.0f};
    std::int64_t                 tick{};
    float                        partial{};
    if (std::is_constant_evaluated()) {
        // ReplaySampleTime and std::nextafter are not constexpr in C++20.
        if (time.numerator < 0 || time.denominator <= 0) return invalid;
        auto const remainder = time.numerator % time.denominator;
        tick                 = time.numerator / time.denominator + (remainder != 0);
        constexpr float belowOne = 1.0f - std::numeric_limits<float>::epsilon() / 2.0f;
        auto const fraction = static_cast<float>(static_cast<long double>(remainder) / time.denominator);
        partial             = remainder == 0 ? 1.0f : std::min(fraction, belowOne);
    } else {
        if (!time.isValid()) return invalid;
        tick    = time.requiredAppliedTick();
        partial = time.partialTick();
    }
    if (previous < 0 || changed || tick < previous) return {true, tick, 0, partial};
    auto const delta = tick - previous;
    bool const snap  = delta > maxCatchUp;
    return {snap, tick, snap ? 0 : delta, partial};
}

struct HandPassSelectionInput {
    bool         subjectSleeping{};
    bool         sameActor{};
    bool         subjectUsingItemFlag{};
    std::int32_t subjectGameType{-1};
    bool         hasBorrowedUse{};
    std::int32_t borrowedUseDuration{};
    bool         hasSwingOffsets{};
    bool         swingSnapshotsValid{};
    bool         animContextChanged{};
    bool         sampleTimeValid{};
    bool         subjectSneaking{};
    bool         subjectBlocking{};
    bool         subjectTransitionBlocking{};
};

struct HandPassSelection {
    bool hideHand{};
    bool copyUsingItem{};
    bool copySwing{};
    bool resetHandAnimation{};
    bool mirrorSneaking{};
    bool mirrorBlocking{};
    bool mirrorTransitionBlocking{};
};

[[nodiscard]] constexpr std::int32_t
resolveHandPassGameType(std::int32_t subjectGameType, std::int32_t worldDefaultGameType = -1) noexcept {
    constexpr std::int32_t survival    = 0;
    constexpr std::int32_t creative    = 1;
    constexpr std::int32_t adventure   = 2;
    constexpr std::int32_t spectator   = 6;
    constexpr std::int32_t gameDefault = 5;
    auto const isExplicit = [](std::int32_t mode) noexcept {
        return mode == survival || mode == creative || mode == adventure || mode == spectator;
    };
    std::int32_t const resolved =
        subjectGameType == gameDefault && isExplicit(worldDefaultGameType) ? worldDefaultGameType : subjectGameType;
    return isExplicit(resolved) ? resolved : survival;
}

[[nodiscard]] constexpr HandPassSelection evaluateHandPassSelection(HandPassSelectionInput const& in) noexcept {
    constexpr std::int32_t spectator = 6;
    bool const usingItem = in.subjectUsingItemFlag || (in.hasBorrowedUse && in.borrowedUseDuration > 0);
    return {
        .hideHand                 = in.subjectSleeping || in.subjectGameType == spectator,
        .copyUsingItem            = !in.sameActor && usingItem,
        .copySwing                = !in.sameActor && in.hasSwingOffsets && in.swingSnapshotsValid,
        .resetHandAnimation       = in.animContextChanged || !in.sampleTimeValid,
        .mirrorSneaking           = !in.sameActor && in.subjectSneaking,
        .mirrorBlocking           = !in.sameActor && in.subjectBlocking,
        .mirrorTransitionBlocking = !in.sameActor && in.subjectTransitionBlocking,
    };
}

struct SubjectSleepFadeState {
    void const*  subject{};
    std::int64_t lastTick{-1};
    float        sleepTicks{};
    float        viewWeight{};
};

constexpr void stepSubjectSleepFade(
    SubjectSleepFadeState& state,
    void const*            subject,
    bool                   following,
    bool                   thirdPersonFollow,
    bool                   sleeping,
    bool                   allowSleepFade,
    std::int64_t           tick
) noexcept {
    if (!allowSleepFade || !following || !subject) {
        state = {};
        return;
    }
    float sleepTicks = 0.0f;
    if (sleeping && tick >= 0) {
        bool const continued = state.subject == subject && state.lastTick >= 0 && tick >= state.lastTick;
        sleepTicks = continued ? state.sleepTicks + (tick != state.lastTick ? 1.0f : 0.0f) : 1.0f;
    }
    state = {subject, sleeping ? tick : -1, sleepTicks, thirdPersonFollow ? 0.0f : 1.0f};
}

struct ReplayHandArm {
    int   slot{-1};
    float currentHeight{1.0f};
    float oldHeight{1.0f};

    void snap(int newSlot) { *this = ReplayHandArm{newSlot}; }

    // True means the caller should refresh the rendered stack, including changes to ignored metadata.
    [[nodiscard]] bool step(bool sameItem, bool empty, int newSlot) {
        oldHeight          = currentHeight;
        bool const  same   = sameItem && (empty || slot == newSlot);
        float const target = same ? 1.0f : 0.0f;
        currentHeight += std::clamp(target - currentHeight, -HandMaxHeightStep, HandMaxHeightStep);
        if (currentHeight < HandSwapHeight) {
            slot = newSlot;
            return true;
        }
        return same;
    }

    [[nodiscard]] float height(float partialTick) const {
        return std::lerp(oldHeight, currentHeight, std::clamp(partialTick, 0.0f, 1.0f));
    }
};

struct HandSwayVector {
    float x{};
    float y{};
};

struct HandSwayState {
    void const*    subject{}; // Identity only; never dereferenced.
    long double    tick{-1.0L};
    HandSwayVector rotation{};
    HandSwayVector angleVel{};
    HandSwayVector hand{};
    HandSwayVector vel{};

    // Missing rotation/sample or disabled view bobbing invalidates the next spring step.
    void invalidate() { tick = -1.0L; }
};

inline constexpr long double HandSwayResetTicks = 20.0L;

inline void stepHandSway(HandSwayState& sway, void const* subject, long double tick, HandSwayVector rotation) {
    if (sway.subject != subject || sway.tick < 0.0L || tick < sway.tick || tick - sway.tick > HandSwayResetTicks) {
        sway = HandSwayState{subject, tick, rotation};
        return;
    }
    if (tick == sway.tick) return;

    float const dt = std::min(static_cast<float>((tick - sway.tick) / 20.0L), 0.2f);
    sway.tick      = tick;
    auto const wrapDegrees = [](float degrees) {
        degrees = std::fmod(degrees, 360.0f);
        if (degrees >= 180.0f) degrees -= 360.0f;
        if (degrees < -180.0f) degrees += 360.0f;
        return degrees;
    };
    HandSwayVector const turn{wrapDegrees(rotation.x - sway.rotation.x), wrapDegrees(rotation.y - sway.rotation.y)};
    sway.rotation   = rotation;
    sway.angleVel.x = std::clamp(sway.angleVel.x * 0.8f + turn.x / dt * 0.2f, -50.0f, 50.0f);
    sway.angleVel.y = std::clamp(sway.angleVel.y * 0.8f + turn.y / dt * 0.2f, -50.0f, 50.0f);
    for (float left = dt; left > 0.0f;) {
        float const h  = std::min(1.0f / 120.0f, left);
        left          -= h;
        sway.vel.x    += (sway.hand.x * -900.0f + sway.vel.x * -42.0f + sway.angleVel.x * 90.0f) * h;
        sway.vel.y    += (sway.hand.y * -900.0f + sway.vel.y * -42.0f + sway.angleVel.y * 90.0f) * h;
        sway.hand.x   += h * sway.vel.x;
        sway.hand.y   += h * sway.vel.y;
    }
    if (std::abs(sway.vel.x) >= 1000.0f || std::abs(sway.vel.y) >= 1000.0f) sway.vel = {};
}

// Restore only selections we still own. Native inventory updates can replace them between presentations.
class RecorderHotbarOverride {
    int mSaved{-1};
    int mWritten{-1};

public:
    template <class Select>
    bool sync(int live, std::optional<int> requested, Select select, bool restoreWhenUnset = true) {
        if (live != mWritten) mWritten = -1;
        if (!requested) {
            if (!restoreWhenUnset) return true;
            if (mWritten >= 0 && live != mSaved && !select(mSaved)) return false;
            mWritten = -1;
            return true;
        }
        if (live < 0 || live > 8 || *requested < 0 || *requested > 8) return false;
        if (live == *requested) return true;
        if (!select(*requested)) return false;
        if (mWritten < 0) mSaved = live;
        mWritten = *requested;
        return true;
    }
};

[[nodiscard]] inline std::optional<game::SubjectHandPass>
subjectHandPass(game::Presentation const& presentation, game::WorldGuard guard) noexcept {
    auto const& o = presentation.observer;
    if (!o.followActive || presentation.camera.thirdPerson || !presentation.visibility.firstPersonHandsVisible
        || (!o.subjectActorId && !o.followedRuntimeId))
        return std::nullopt;
    return game::SubjectHandPass{
        guard,
        o.subjectActorId,
        o.followedRuntimeId,
        o.followingRecorder,
        o.mirrorSkin,
        o.mirrorHud
    };
}

} // namespace playback::core::replay

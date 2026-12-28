#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace playback::core::replay {

inline constexpr float HandMaxHeightStep = 0.4f;
inline constexpr float HandSwapHeight    = 0.1f;
inline constexpr int   HandOffhandSlot   = 0;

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
};

struct HandPassSelection {
    bool hideHand{};
    bool copyUsingItem{};
    bool copySwing{};
    bool resetHandAnimation{};
};

[[nodiscard]] constexpr HandPassSelection evaluateHandPassSelection(HandPassSelectionInput const& in) noexcept {
    constexpr std::int32_t spectator = 6;
    bool const usingItem = in.subjectUsingItemFlag || (in.hasBorrowedUse && in.borrowedUseDuration > 0);
    return {
        .hideHand           = in.subjectSleeping || in.subjectGameType == spectator,
        .copyUsingItem      = !in.sameActor && usingItem,
        .copySwing          = !in.sameActor && in.hasSwingOffsets && in.swingSnapshotsValid,
        .resetHandAnimation = in.animContextChanged || !in.sampleTimeValid,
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

} // namespace playback::core::replay

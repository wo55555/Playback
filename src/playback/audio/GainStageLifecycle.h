#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace playback::core::audio {

enum class GainStageState : std::uint8_t { Detached, Attached, Failed };
enum class GainStageAction : std::uint8_t { None, Forget, Attach, Detach };

struct GainStageDecision {
    GainStageAction action{GainStageAction::None};
    std::uint64_t   expectedGeneration{0};
};

struct GainRampState {
    std::atomic<float> target{1.0f};
    float              current{1.0f}; // Mixer thread only.
    float              stepPerFrame{0.002f};

    void setTarget(float gain) noexcept {
        target.store(std::isfinite(gain) && gain >= 0.0f ? gain : 0.0f, std::memory_order_relaxed);
    }

    void applyBlock(float const* in, float* out, unsigned int frames, int channels) noexcept {
        if (!in || !out || channels <= 0) {
            return;
        }

        float const goal = target.load(std::memory_order_relaxed);
        for (unsigned int frame = 0; frame < frames; ++frame) {
            current = std::clamp(goal, current - stepPerFrame, current + stepPerFrame);
            for (int channel = 0; channel < channels; ++channel) {
                *out++ = *in++ * current;
            }
        }
    }
};

class GainStageLifecycle {
public:
    enum class OwnerSystemStatus : std::uint8_t { Live, Releasing, ConfirmedReleased, Unhooked };

    void setTargetGain(float targetGain) noexcept { mTargetGain = targetGain; }

    [[nodiscard]] float          targetGain() const noexcept { return mTargetGain; }
    [[nodiscard]] GainStageState state() const noexcept { return mState; }
    [[nodiscard]] std::uint64_t  ownerGeneration() const noexcept { return mOwnerGeneration; }

    // None means no graph change. An idle stage satisfies an inactive unity-gain request;
    // active or non-unity requests require a live attachment and the required DSP APIs.
    // Legacy single-system callers treat a changed generation as confirmed destruction.
    [[nodiscard]] GainStageDecision planApply(
        bool          hasLiveSystem,
        std::uint64_t liveGeneration,
        bool          allowStageChange,
        bool          hasRequiredApis,
        bool          ownerStillLive         = false,
        bool          ownerConfirmedReleased = true
    ) noexcept {
        bool const sameOwner = hasLiveSystem && liveGeneration != 0 && liveGeneration == mOwnerGeneration;
        auto const status    = sameOwner || ownerStillLive ? OwnerSystemStatus::Live
                             : ownerConfirmedReleased      ? OwnerSystemStatus::ConfirmedReleased
                                                           : OwnerSystemStatus::Unhooked;
        return planApply(hasLiveSystem, liveGeneration, allowStageChange, hasRequiredApis, status);
    }

    [[nodiscard]] GainStageDecision planApply(
        bool              hasLiveSystem,
        std::uint64_t     liveGeneration,
        bool              allowStageChange,
        bool              hasRequiredApis,
        OwnerSystemStatus ownerStatus
    ) noexcept {
        bool const live = hasLiveSystem && liveGeneration != 0;
        if (mState == GainStageState::Attached) {
            if (ownerStatus == OwnerSystemStatus::ConfirmedReleased) return {GainStageAction::Forget, mOwnerGeneration};
            if (ownerStatus != OwnerSystemStatus::Live || !allowStageChange) return {};
            if (live && liveGeneration == mOwnerGeneration) return {};
            return {GainStageAction::Detach, mOwnerGeneration};
        }

        if (!allowStageChange || !live || !hasRequiredApis) {
            return {};
        }
        if (mState == GainStageState::Failed && liveGeneration == mOwnerGeneration) {
            return {};
        }
        return {GainStageAction::Attach, liveGeneration};
    }

    // None normally means detached; while releasing, the attachment must survive a possible rollback.
    [[nodiscard]] GainStageDecision planReset(bool hasLiveSystem, std::uint64_t liveGeneration) noexcept {
        bool const ownsLiveSystem = hasLiveSystem && liveGeneration != 0 && liveGeneration == mOwnerGeneration;
        return planReset(hasLiveSystem, liveGeneration, ownsLiveSystem, !ownsLiveSystem);
    }

    [[nodiscard]] GainStageDecision planReset(
        bool          hasLiveSystem,
        std::uint64_t liveGeneration,
        bool          ownerStillLive,
        bool          ownerConfirmedReleased
    ) noexcept {
        auto const status = ownerStillLive         ? OwnerSystemStatus::Live
                          : ownerConfirmedReleased ? OwnerSystemStatus::ConfirmedReleased
                                                   : OwnerSystemStatus::Unhooked;
        return planReset(hasLiveSystem, liveGeneration, status);
    }

    [[nodiscard]] GainStageDecision
    planReset(bool /*hasLiveSystem*/, std::uint64_t /*liveGeneration*/, OwnerSystemStatus ownerStatus) noexcept {
        mTargetGain = 1.0f;
        if (mState == GainStageState::Attached) {
            if (ownerStatus == OwnerSystemStatus::Releasing) return {};
            if (ownerStatus == OwnerSystemStatus::Live) return {GainStageAction::Detach, mOwnerGeneration};
            return {GainStageAction::Forget, mOwnerGeneration};
        }
        if (mState == GainStageState::Failed) {
            onDetachedOrForgotten();
        }
        return {};
    }

    void onAttached(std::uint64_t generation) noexcept {
        mState           = GainStageState::Attached;
        mOwnerGeneration = generation;
    }

    void onAttachFailed(std::uint64_t generation) noexcept {
        mState           = GainStageState::Failed;
        mOwnerGeneration = generation;
    }

    void onDetachedOrForgotten() noexcept {
        mState           = GainStageState::Detached;
        mOwnerGeneration = 0;
    }

private:
    GainStageState mState{GainStageState::Detached};
    std::uint64_t  mOwnerGeneration{0};
    float          mTargetGain{1.0f};
};

} // namespace playback::core::audio

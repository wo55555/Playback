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
        bool const live = hasLiveSystem && liveGeneration != 0;
        if (mState == GainStageState::Attached) {
            if (live && liveGeneration == mOwnerGeneration) return {};
            if (ownerStillLive) {
                if (allowStageChange) return {GainStageAction::Detach, mOwnerGeneration};
                return {};
            }
            if (ownerConfirmedReleased) return {GainStageAction::Forget, mOwnerGeneration};
            return {};
        }

        if (!allowStageChange || !live || !hasRequiredApis) {
            return {};
        }
        if (mState == GainStageState::Failed && liveGeneration == mOwnerGeneration) {
            return {};
        }
        return {GainStageAction::Attach, liveGeneration};
    }

    // None is a successful reset: there is no attachment to release.
    [[nodiscard]] GainStageDecision planReset(bool hasLiveSystem, std::uint64_t liveGeneration) noexcept {
        bool const ownsLiveSystem = hasLiveSystem && liveGeneration != 0 && liveGeneration == mOwnerGeneration;
        return planReset(hasLiveSystem, liveGeneration, ownsLiveSystem, !ownsLiveSystem);
    }

    [[nodiscard]] GainStageDecision planReset(
        bool /*hasLiveSystem*/,
        std::uint64_t /*liveGeneration*/,
        bool ownerStillLive,
        bool /*ownerConfirmedReleased*/
    ) noexcept {
        mTargetGain = 1.0f;
        if (mState == GainStageState::Attached) {
            // Explicit reset also forgets unconfirmed owners when hooks no longer permit safe graph calls.
            return {ownerStillLive ? GainStageAction::Detach : GainStageAction::Forget, mOwnerGeneration};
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

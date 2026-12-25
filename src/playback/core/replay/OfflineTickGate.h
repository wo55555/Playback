#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace playback::core::runtime {

struct OfflineReplayTickToken {
    uint64_t id{};

    [[nodiscard]] explicit operator bool() const noexcept { return id != 0; }
};

struct OfflineReplayTickCompletion {
    uint64_t token{};
    int      replayTickBefore{};
    int      replayTickAfter{};
    bool     clientTickExecuted{};

    [[nodiscard]] int replayTicksAdvanced() const noexcept { return replayTickAfter - replayTickBefore; }
};

enum class OfflineReplayTickRequestResult : uint8_t { Requested, Unavailable, Busy };

// How long requested ticks waited for the game's own 20 Hz timer to hand them to the gate.
struct OfflineReplayTickPacing {
    uint64_t requests{};
    uint64_t claims{};
    uint64_t claimLatencyMicros{};
    uint64_t maxClaimLatencyMicros{};
};

struct OfflineTickClaim {
    bool                    controlled{};
    std::optional<uint64_t> token;
};

// Pure deterministic offline replay tick gate state machine.
// Lock-free; callers are responsible for external synchronization.
class OfflineTickGate {
public:
    using Clock     = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    [[nodiscard]] bool begin() noexcept {
        if (mActive) return false;

        mActive = true;
        mPendingToken.reset();
        mInFlightToken.reset();
        mCompletedToken.reset();
        mCompletion.reset();
        return true;
    }

    void end() noexcept {
        mActive = false;
        mPendingToken.reset();
        mInFlightToken.reset();
        mCompletedToken.reset();
        mCompletion.reset();
    }

    [[nodiscard]] bool isActive() const noexcept { return mActive; }

    [[nodiscard]] OfflineReplayTickRequestResult
    request(OfflineReplayTickToken& token, TimePoint now = Clock::now()) noexcept {
        token = {};
        if (!mActive) {
            return OfflineReplayTickRequestResult::Unavailable;
        }
        if (mPendingToken || mInFlightToken) {
            return OfflineReplayTickRequestResult::Busy;
        }

        token.id = mNextTokenId++;
        if (mNextTokenId == 0) ++mNextTokenId;
        mPendingToken = token.id;
        mRequestedAt  = now;
        ++mPacing.requests;
        mCompletedToken.reset();
        mCompletion.reset();
        return OfflineReplayTickRequestResult::Requested;
    }

    [[nodiscard]] OfflineTickClaim claim(TimePoint now = Clock::now()) noexcept {
        if (!mActive) return {};
        if (!mPendingToken || mInFlightToken) return {true, std::nullopt};

        mInFlightToken = mPendingToken;
        mPendingToken.reset();

        auto const waited = static_cast<uint64_t>(
            std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(now - mRequestedAt).count())
        );
        ++mPacing.claims;
        mPacing.claimLatencyMicros    += waited;
        mPacing.maxClaimLatencyMicros  = std::max(mPacing.maxClaimLatencyMicros, waited);
        return {true, mInFlightToken};
    }

    bool complete(uint64_t token, int replayTickBefore, int replayTickAfter) noexcept {
        if (!mActive || !mInFlightToken || *mInFlightToken != token) {
            return false;
        }

        mInFlightToken.reset();
        mCompletedToken = token;
        mCompletion     = OfflineReplayTickCompletion{
            token,
            replayTickBefore,
            replayTickAfter,
            true,
        };
        return true;
    }

    [[nodiscard]] bool wasCompleted(OfflineReplayTickToken token) const noexcept {
        if (!token) return false;
        return mActive && mCompletedToken && *mCompletedToken == token.id;
    }

    [[nodiscard]] std::optional<OfflineReplayTickCompletion> completion(OfflineReplayTickToken token) const noexcept {
        if (!token || !mActive || !mCompletion || mCompletion->token != token.id) {
            return std::nullopt;
        }
        return mCompletion;
    }

    [[nodiscard]] bool hasPending() const noexcept {
        return mActive && mPendingToken.has_value() && !mInFlightToken.has_value();
    }

    [[nodiscard]] OfflineReplayTickPacing takePacing() noexcept {
        return std::exchange(mPacing, OfflineReplayTickPacing{});
    }

private:
    bool                                       mActive{};
    uint64_t                                   mNextTokenId{1};
    std::optional<uint64_t>                    mPendingToken;
    std::optional<uint64_t>                    mInFlightToken;
    std::optional<uint64_t>                    mCompletedToken;
    std::optional<OfflineReplayTickCompletion> mCompletion;
    TimePoint                                  mRequestedAt{};
    OfflineReplayTickPacing                    mPacing{};
};

// Match Windows: set the hand renderer's mLastTime to now - 50 ms only before a granted
// offline tick, leaving mElapsed to the native renderer.
inline constexpr std::chrono::milliseconds kOfflineHandClockStep{50};

[[nodiscard]] constexpr bool shouldStepOfflineHandClock(bool inGrantedOfflineTick) noexcept {
    return inGrantedOfflineTick;
}

[[nodiscard]] constexpr std::chrono::steady_clock::time_point
offlineHandClockLastTime(std::chrono::steady_clock::time_point now) noexcept {
    return now - kOfflineHandClockStep;
}

} // namespace playback::core::runtime

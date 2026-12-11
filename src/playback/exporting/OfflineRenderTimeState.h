#pragma once

#include "playback/exporting/OfflineRenderClockHooks.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>

namespace playback::exporting {

// Exposure adaptation snaps on a large dt; timelapse frames would otherwise jump it every frame.
inline constexpr double kVibrantMaxStepSeconds = 0.1;

struct OfflineRenderTimeStats {
    std::array<uint64_t, 4> tokens{};
    std::array<uint64_t, 4> renders{};
    uint64_t                advances{};
    double                  expectedSeconds{};
    uint64_t                nativeFrames{};
    uint64_t                screenRenders{};
    bool                    captureSeen{};
    uint64_t                sinceCapture{};
    uint64_t                captureGaps{};
    uint64_t                extraPerCaptureMin{std::numeric_limits<uint64_t>::max()};
    uint64_t                extraPerCaptureMax{};
};

struct OfflineRenderTimeStep {
    double seconds{0.0};
    double vibrantSeconds{0.0};
    bool   stepped{false};
};

class OfflineRenderTimeState {
public:
    bool begin(std::chrono::steady_clock::time_point now) noexcept {
        if (mSessionOpen) return false;
        mSessionOpen   = true;
        mStats         = {};
        mInterfaceTime = {};
        mScreenTimes.clear();
        mLastFrameAt = now;
        mRenderSceneStep.reset();
        return true;
    }

    bool end() noexcept {
        if (!mSessionOpen) return false;
        mSessionOpen = false;
        mRenderSceneStep.reset();
        mScreenTimes.clear();
        return true;
    }

    [[nodiscard]] bool isOpen() const noexcept { return mSessionOpen; }

    [[nodiscard]] OfflineRenderTimeStep advance(
        OfflineRenderClockKind                kind,
        float                                 deltaTicks,
        bool                                  firstRender,
        std::chrono::steady_clock::time_point now
    ) noexcept {
        if (!mSessionOpen) return {};
        auto const index = static_cast<size_t>(kind);
        ++mStats.renders[index];
        if (kind == OfflineRenderClockKind::Capture && firstRender) {
            if (mStats.captureSeen) {
                ++mStats.captureGaps;
                mStats.extraPerCaptureMin = std::min(mStats.extraPerCaptureMin, mStats.sinceCapture);
                mStats.extraPerCaptureMax = std::max(mStats.extraPerCaptureMax, mStats.sinceCapture);
            }
            mStats.captureSeen  = true;
            mStats.sinceCapture = 0;
        } else if (mStats.captureSeen) {
            ++mStats.sinceCapture;
        }
        if (firstRender) ++mStats.tokens[index];
        mLastFrameAt = now;

        double const seconds = static_cast<double>(deltaTicks) / 20.0;
        // The scene holds still through warm-up, so only the renderers' time runs there.
        mRenderSceneStep =
            kind != OfflineRenderClockKind::Warmup && seconds > 0.0
                ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds))
                : std::chrono::nanoseconds{};
        if (!(seconds > 0.0)) return {};

        ++mStats.advances;
        mStats.expectedSeconds += seconds;
        mInterfaceTime += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds));
        return OfflineRenderTimeStep{
            .seconds        = seconds,
            .vibrantSeconds = std::min(seconds, kVibrantMaxStepSeconds),
            .stepped        = true,
        };
    }

    void finishRender() noexcept { mRenderSceneStep.reset(); }

    bool advanceForNativeFrame(std::chrono::steady_clock::time_point now) noexcept {
        if (!mSessionOpen) return false;
        ++mStats.nativeFrames;
        auto const elapsed  = std::max(now - mLastFrameAt, std::chrono::steady_clock::duration{});
        mInterfaceTime     += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
        mLastFrameAt        = now;
        return true;
    }

    [[nodiscard]] std::optional<std::chrono::nanoseconds> takeScreenStep(void const* screen) noexcept {
        if (!mSessionOpen) return std::nullopt;
        ++mStats.screenRenders;
        auto const entry = mScreenTimes.try_emplace(screen, mInterfaceTime).first;
        auto const step  = mInterfaceTime - entry->second;
        entry->second    = mInterfaceTime;
        return step;
    }

    [[nodiscard]] std::optional<std::chrono::nanoseconds> takeRenderSceneStep() noexcept {
        if (!mSessionOpen) return std::nullopt;
        // Only the first tick of a render gets the step; a second one in the same render adds nothing.
        return std::exchange(
            mRenderSceneStep,
            mRenderSceneStep ? std::optional{std::chrono::nanoseconds{}} : std::nullopt
        );
    }

    [[nodiscard]] std::chrono::nanoseconds interfaceTime() const noexcept { return mInterfaceTime; }

    [[nodiscard]] OfflineRenderTimeStats const& stats() const noexcept { return mStats; }

private:
    bool                                                      mSessionOpen{false};
    std::chrono::nanoseconds                                  mInterfaceTime{};
    std::unordered_map<void const*, std::chrono::nanoseconds> mScreenTimes;
    std::optional<std::chrono::nanoseconds>                   mRenderSceneStep;
    std::chrono::steady_clock::time_point                     mLastFrameAt{};
    OfflineRenderTimeStats                                    mStats;
};

} // namespace playback::exporting

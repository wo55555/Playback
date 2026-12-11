#pragma once

#include "OfflineRenderClockHooks.h"

#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/runtime/ClientTickHooks.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace playback::visuals {
class IExportFrameCapture;
}

namespace playback::exporting {

// Platform calls OfflineRenderBoundary makes. Null functions are unbound; nothing consumes the port yet.
struct OfflineRenderPlatformPort {
    std::function<bool()> isClockInstalled;

    std::function<OfflineRenderClockPublishResult(OfflineRenderClockSample, OfflineRenderClockToken&)>
                                                 publishClockSample;
    std::function<void(OfflineRenderClockToken)> markCaptureArmed;
    std::function<void(OfflineRenderClockToken)> clearClockSample;
    std::function<bool(OfflineRenderClockToken)> retryMissedScene;
    std::function<bool(OfflineRenderClockToken)> wasSampleApplied;

    std::function<bool()>                                                                    beginTickGate;
    std::function<void()>                                                                    endTickGate;
    std::function<runtime::OfflineReplayTickRequestResult(runtime::OfflineReplayTickToken&)> requestTick;
    std::function<bool(runtime::OfflineReplayTickToken)>                                     wasTickCompleted;
    std::function<std::optional<runtime::OfflineReplayTickCompletion>(runtime::OfflineReplayTickToken)> tickCompletion;

    std::function<std::optional<keyframe::CameraRenderState>()> rendererCamera;

    std::function<void(core::replay::EntityVisibilityState)> pushEntityVisibility;

    // Solid sky the export forces, and the state to put back when it ends. Null is unbound.
    std::function<void(bool, uint32_t)>                       setSolidSky;
    std::function<std::optional<std::pair<bool, uint32_t>>()> skyBeforeForce;

    visuals::IExportFrameCapture* capture{};

    // Null means std::chrono::steady_clock::now.
    std::function<std::chrono::steady_clock::time_point()> now;
};

[[nodiscard]] inline std::chrono::steady_clock::time_point nowOr(OfflineRenderPlatformPort const& port) {
    return port.now ? port.now() : std::chrono::steady_clock::now();
}

// Windows binding. Defined only in the Windows build of the exporting layer.
[[nodiscard]] OfflineRenderPlatformPort makeWindowsOfflineRenderPlatformPort(visuals::IExportFrameCapture& capture);

} // namespace playback::exporting

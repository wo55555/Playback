#pragma once

#include "ExportDriverPlatformPort.h"
#include "IOfflineRenderFrameExecutor.h"
#include "OfflineRenderPlatformPort.h"

#include "playback/visuals/ExportFrameCapture.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

namespace playback::exporting {

class SoftwareOfflineRenderState;

enum class SoftwareOfflineRenderTimingMode : uint8_t { NativeRequired, SoftwareCounters };

// Both modes use presentedFrameCount to observe a sample landing. Only SoftwareCounters allows counters
// to stand in for the native render clock and tick gate.
struct SoftwareOfflineRenderSources {
    SoftwareOfflineRenderTimingMode timingMode{SoftwareOfflineRenderTimingMode::NativeRequired};

    std::function<uint64_t()>                              clientUpdateCount;
    std::function<uint64_t()>                              presentedFrameCount;
    std::function<std::chrono::steady_clock::time_point()> now;
    // Applied replay tick, the value ClientTickHooks reads from ReplaySession before and after the client tick.
    // The platform supplies IReplaySession::getAppliedReplayTick. Null reports 0 for both ends of the completion.
    std::function<int()>          sessionTick;
    visuals::IExportFrameCapture* capture{};

    // Optional visual/camera bindings forwarded to OfflineRenderPlatformPort when set.
    std::function<std::optional<keyframe::CameraRenderState>()> rendererCamera;
    std::function<void(core::replay::EntityVisibilityState)>    pushEntityVisibility;
    std::function<void(bool, uint32_t)>                         setSolidSky;
    std::function<std::optional<std::pair<bool, uint32_t>>()>   skyBeforeForce;

    // A successful native begin selects these callbacks for the lifetime of the gate. Only SoftwareCounters
    // may use clientUpdateCount when native begin is missing or fails.
    std::function<bool()>                                                                    beginTickGate;
    std::function<void()>                                                                    endTickGate;
    std::function<runtime::OfflineReplayTickRequestResult(runtime::OfflineReplayTickToken&)> requestTick;
    std::function<bool(runtime::OfflineReplayTickToken)>                                     wasTickCompleted;
    std::function<std::optional<runtime::OfflineReplayTickCompletion>(runtime::OfflineReplayTickToken)> tickCompletion;
    std::function<runtime::OfflineReplayTickPacing()>                                                   takeTickPacing;

    // NativeRequired needs an installation check. An uninstalled clock also needs a hook and a positive
    // availability probe. Both probes must be read-only; only the hook changes clock state.
    std::function<bool(bool)>                                hookOfflineRenderClock;
    std::function<bool()>                                    isOfflineRenderClockInstalled;
    std::function<bool()>                                    isOfflineRenderClockAvailable;
    std::function<void()>                                    beginRenderTime;
    std::function<void(OfflineRenderClockKind, float, bool)> advanceRenderTime;
    std::function<void()>                                    finishRenderTime;
    std::function<void()>                                    endRenderTime;
    std::function<void(bool)>                                setExportThrottlingDisabled;
    std::function<void(bool)>                                setSubjectHidden;
    std::function<void(bool)>                                setSubjectThirdPerson;

    // Optional render-size hooks. When resolutionX > 0 and resolutionY > 0, configureRenderSize receives the
    // supersampled (resolutionX * ssaa, resolutionY * ssaa) dimensions on open(). restoreRenderSize is always
    // invoked on close() when render size was configured.
    std::function<bool(uint32_t width, uint32_t height)> configureRenderSize;
    std::function<void()>                                restoreRenderSize;
};

// Publishing requires a ready clock. wasSampleApplied becomes true once presentedFrameCount advances past the
// count sampled at publish. The counter-based tick gate samples sessionTick at request and again when
// clientUpdateCount advances. A null sessionTick reports 0 and 0.
// One state per export. The platform port and the frame executor must share it: the executor reports Executed only
// once the port's published sample has been applied.
[[nodiscard]] std::shared_ptr<SoftwareOfflineRenderState>
makeSoftwareOfflineRenderState(SoftwareOfflineRenderSources sources);

[[nodiscard]] OfflineRenderPlatformPort
makeSoftwareOfflineRenderPlatformPort(std::shared_ptr<SoftwareOfflineRenderState> const& state);

// open succeeds. executeSample and executeWarmup return Executed once the sample is applied, status reports uiStable,
// and extraRenders is 0.
[[nodiscard]] std::unique_ptr<IOfflineRenderFrameExecutor>
makeSoftwareFrameExecutor(std::shared_ptr<SoftwareOfflineRenderState> const& state);

// The driver and render boundary share the same clock readiness rule. The driver owns clock changes and
// export throttling; the frame executor owns the render-time scope.
[[nodiscard]] ExportDriverPlatformPort makeSoftwareExportDriverPlatformPort(SoftwareOfflineRenderSources sources);

[[nodiscard]] inline OfflineRenderPlatformPort
makeSoftwareOfflineRenderPlatformPort(SoftwareOfflineRenderSources sources) {
    return makeSoftwareOfflineRenderPlatformPort(makeSoftwareOfflineRenderState(std::move(sources)));
}

[[nodiscard]] inline std::unique_ptr<IOfflineRenderFrameExecutor>
makeSoftwareFrameExecutor(SoftwareOfflineRenderSources sources) {
    return makeSoftwareFrameExecutor(makeSoftwareOfflineRenderState(std::move(sources)));
}

} // namespace playback::exporting

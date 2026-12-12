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

// Platform counters the software seams poll. The Android wiring supplies them; nothing here reads the game.
// clientUpdateCount is the count of executed game client updates (AndroidGameRuntime mUpdateTicks).
// presentedFrameCount is the count of frames the compositor has presented; the software clock cannot change render
// time, so a published sample counts as applied once that count moves past the publish point.
struct SoftwareOfflineRenderSources {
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

    // Optional native tick-gate overrides. When beginTickGate is bound and returns true, tick-gate calls delegate
    // to these callbacks instead of the software clientUpdateCount gate.
    std::function<bool()>                                                                    beginTickGate;
    std::function<void()>                                                                    endTickGate;
    std::function<runtime::OfflineReplayTickRequestResult(runtime::OfflineReplayTickToken&)> requestTick;
    std::function<bool(runtime::OfflineReplayTickToken)>                                     wasTickCompleted;
    std::function<std::optional<runtime::OfflineReplayTickCompletion>(runtime::OfflineReplayTickToken)> tickCompletion;
    std::function<runtime::OfflineReplayTickPacing()>                                                   takeTickPacing;

    // Optional render-time, offline clock, and camera-subject hooks.
    std::function<bool(bool)>                                hookOfflineRenderClock;
    std::function<bool()>                                    isOfflineRenderClockInstalled;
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

// Clock publish returns Published. wasSampleApplied becomes true once presentedFrameCount advances past the count
// sampled at publish. The tick gate arms on requestTick and completes once clientUpdateCount advances. tickCompletion
// reports clientTickExecuted and the session tick sampled at the request and again when the update landed, which is
// what the Windows gate records around its client tick. A null sessionTick reports 0 and 0.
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

// Reports the idle-detection guard and the offline render clock as installed. hookOfflineRenderClock is a no-op that
// returns true. makeRenderBoundary builds an OfflineRenderBoundary from the software port and executor. Audio and
// eco-mode hooks stay unbound; ReplayExportDriver treats a null function as skipped.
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

#include "playback/exporting/OfflineRenderPlatformPort.h"

#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/platform/windows/hooks/WindowsExportPlatformPorts.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include <utility>

namespace playback::exporting {

OfflineRenderPlatformPort makeWindowsOfflineRenderPlatformPort(visuals::IExportFrameCapture& capture) {
    OfflineRenderPlatformPort port;
    port.isClockInstalled   = [] { return isOfflineRenderClockInstalled(); };
    port.publishClockSample = [](OfflineRenderClockSample sample, OfflineRenderClockToken& token) {
        return publishOfflineRenderClockSample(std::move(sample), token);
    };
    port.markCaptureArmed = [](OfflineRenderClockToken token) { markOfflineRenderClockCaptureArmed(token); };
    port.clearClockSample = [](OfflineRenderClockToken token) { clearOfflineRenderClockSample(token); };
    port.retryMissedScene = [](OfflineRenderClockToken token) { return retryMissedOfflineRenderScene(token); };
    port.wasSampleApplied = [](OfflineRenderClockToken token) { return wasOfflineRenderClockSampleApplied(token); };

    port.beginTickGate = [] { return runtime::beginOfflineReplayTickGate(); };
    port.endTickGate   = [] { runtime::endOfflineReplayTickGate(); };
    port.requestTick = [](runtime::OfflineReplayTickToken& token) { return runtime::requestOfflineReplayTick(token); };
    port.wasTickCompleted = [](runtime::OfflineReplayTickToken token) {
        return runtime::wasOfflineReplayTickCompleted(token);
    };
    port.tickCompletion = [](runtime::OfflineReplayTickToken token) {
        return runtime::getOfflineReplayTickCompletion(token);
    };

    port.rendererCamera = [] { return editor::graphics::currentRendererCameraState(); };

    port.pushEntityVisibility = [](core::replay::EntityVisibilityState state) {
        visuals::EntityVisibilitySnapshot snapshot;
        snapshot.hiddenUniqueIds   = std::move(state.hiddenUniqueIds);
        snapshot.hidePlayers       = state.hidePlayers;
        snapshot.hideSpectators    = state.hideSpectators;
        snapshot.hideHostileMobs   = state.hideHostileMobs;
        snapshot.hidePassiveMobs   = state.hidePassiveMobs;
        snapshot.hideItemDrops     = state.hideItemDrops;
        snapshot.hideXpOrbs        = state.hideXpOrbs;
        snapshot.hideProjectiles   = state.hideProjectiles;
        snapshot.hideOtherEntities = state.hideOtherEntities;
        snapshot.hideParticles     = state.hideParticles;
        visuals::setEntityVisibility(std::move(snapshot));
    };

    port.setSolidSky    = [](bool enabled, uint32_t color) { visuals::setReplaySolidSky(enabled, color); };
    port.skyBeforeForce = []() -> std::optional<std::pair<bool, uint32_t>> {
        auto const before = visuals::getReplaySkyStatus();
        return std::pair{before.solid, before.color};
    };

    port.capture = &capture;
    return port;
}

} // namespace playback::exporting

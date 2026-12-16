#include "playback/platform/windows/replay/WindowsReplayHost.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/platform/windows/hooks/OfflineRenderFrameExecutor.h"
#include "playback/platform/windows/hooks/WindowsExportPlatformPorts.h"
#include "playback/platform/windows/keyframe/FirstPersonView.h"
#include "playback/platform/windows/render/ImGuiRenderer.h"
#include "playback/platform/windows/replay/WindowsNativeObserverCamera.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include <utility>

namespace playback::platform::windows::replay {

void WindowsReplayHost::initExportService() {
    exporting::ExportCoordinatorPorts coordinator;
    coordinator.makeWriter = [](exporting::ExportFormat format) -> std::unique_ptr<exporting::IFrameWriter> {
        if (format == exporting::ExportFormat::Mp4Video) return std::make_unique<exporting::FfmpegVideoWriter>();
        return std::make_unique<exporting::PngSequenceWriter>();
    };
    coordinator.isFormatAvailable = [](exporting::ExportFormat) { return exporting::FfmpegVideoWriter::isAvailable(); };
    coordinator.onFrameAccepted   = [](uint64_t frameIndex, bool hardCut, bool muteAudio) {
        playback::audio::exportcap::onFrameAccepted(frameIndex, hardCut, muteAudio);
    };

    exporting::ExportKeyframePorts keyframes;
    keyframes.session                  = mEngine.get();
    keyframes.sampleRecordedPlayerView = [](visuals::ReplaySampleTime const& time) {
        return keyframe::sampleRecordedPlayerView(time);
    };
    // Export visibility is independent of the native entity view's Follow hide reason.
    keyframes.setSubjectHidden = [](bool hidden) {
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Export, hidden);
    };
    keyframes.setSubjectThirdPerson = [](bool thirdPerson) { visuals::setReplaySubjectThirdPerson(thirdPerson); };

    auto driver               = exporting::makeWindowsExportDriverPlatformPort();
    driver.makeRenderBoundary = [this](ports::IReplaySession& session) {
        auto renderPort = exporting::makeWindowsOfflineRenderPlatformPort(editor::graphics::gImGuiRenderer);
        renderPort.setExportChunkFadeSkip    = visuals::setExportChunkFadeSkip;
        renderPort.snapLoadedRenderChunkFade = [this] {
            auto* const client = getExportClientInstance();
            auto const  dim    = getObserverDimensionId();
            if (client && dim) visuals::snapLoadedRenderChunkFade(client, *dim);
        };
        renderPort.sampleChunkSettle = [this]() -> std::optional<exporting::ExportChunkSettleSample> {
            auto* const client = getExportClientInstance();
            auto const  dim    = getObserverDimensionId();
            if (!client || !dim) return std::nullopt;
            auto const snap = visuals::sampleExportRenderChunkSettle(client, *dim);
            return exporting::ExportChunkSettleSample{
                .inFlight                  = snap.inFlight,
                .builtChunks               = snap.builtChunks,
                .chunkQueueSize            = snap.chunkQueueSize,
                .terrainChunkQueueSize     = snap.terrainChunkQueueSize,
                .cullPending               = snap.cullPending,
                .observerServerSyncPending = mObserverCamera->hasPendingObserverServerSync(),
            };
        };
        renderPort.renderChunkProgressCounter = visuals::getRenderChunkProgressCounter;
        return std::make_unique<exporting::OfflineRenderBoundary>(
            session,
            std::move(renderPort),
            std::make_unique<exporting::OfflineRenderFrameExecutor>(session, editor::graphics::gImGuiRenderer)
        );
    };

    mExportService = std::make_unique<exporting::ReplayExportService>(
        *mEngine,
        std::move(coordinator),
        std::move(driver),
        std::move(keyframes),
        exporting::ReplayExportServiceOptions{
            .isFormatAvailable =
                [](exporting::ExportFormat format) {
                    return format == exporting::ExportFormat::PngSequence
                        || exporting::FfmpegVideoWriter::isAvailable();
                },
            // The clock is installed lazily; the driver checks live renderer and audio readiness at use time.
            .exportAvailable = exporting::isOfflineRenderClockAvailable(),
        }
    );
    mEngine->setSaveLayoutPreferencesCallback([] {
        if (auto* store = ports::tryPreferencesStore()) {
            auto const& rc = ports::platformHost().config().replay;
            store->saveReplayPreferences({rc.disableServerResourcePacks, rc.ignoredCustomPackets});
        }
    });
    mEngine->attachExportService(mExportService.get());
}

} // namespace playback::platform::windows::replay

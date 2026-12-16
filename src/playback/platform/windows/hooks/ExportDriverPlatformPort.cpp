#include "playback/exporting/ExportDriverPlatformPort.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/platform/windows/hooks/IdleDetectionHooks.h"
#include "playback/platform/windows/hooks/WindowsExportPlatformPorts.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"

namespace playback::exporting {

ExportDriverPlatformPort makeWindowsExportDriverPlatformPort() {
    ExportDriverPlatformPort port;
    port.isIdleDetectionGuardInstalled = [] { return isIdleDetectionGuardInstalled(); };

    port.hookOfflineRenderClock        = [](bool enable) { return hookOfflineRenderClock(enable); };
    port.isOfflineRenderClockInstalled = [] { return isOfflineRenderClockInstalled(); };
    port.isOfflineRenderClockAvailable = [] { return isOfflineRenderClockAvailable(); };

    port.takeOfflineReplayTickPacing = [] { return runtime::takeOfflineReplayTickPacing(); };

    port.applyExportEcoMode = [](bool active) { applyExportEcoMode(active); };

    port.isGameAudioCaptureAvailable = [] { return audio::exportcap::isAvailable(); };
    port.exportBegin     = [](ExportSettings const& settings) { return audio::exportcap::exportBegin(settings); };
    port.captureOutcome  = [] { return audio::exportcap::captureOutcome(); };
    port.finalizeSidecar = [] { audio::exportcap::finalizeSidecar(); };
    port.sidecarPath     = [] { return audio::exportcap::sidecarPath(); };
    port.exportEnd       = [] { audio::exportcap::exportEnd(); };

    port.muxAudioIntoVideo = [](std::filesystem::path const& videoPath,
                                std::filesystem::path const& sidecarWav,
                                ExportContainer              container,
                                AudioCodec                   codec,
                                uint32_t                     bitrateKbps) {
        return audio::exportmux::muxAudioIntoVideo(videoPath, sidecarWav, container, codec, bitrateKbps);
    };

    port.mixExternalAudioForExport = [](CompiledExportPlan const&                             plan,
                                        std::vector<state::editing::model::AudioTrack> const& tracks,
                                        std::filesystem::path const&                          gameAudioSidecarWav,
                                        std::filesystem::path const&                          outputWavPath) {
        return audio::external::mixExternalAudioForExport(plan, tracks, gameAudioSidecarWav, outputWavPath);
    };

    port.recordExportThroughput = [](uint64_t workPixels, double wallSeconds) {
        recordExportThroughput(workPixels, wallSeconds);
    };
    port.recordExportSize = [](std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes) {
        recordExportSize(key, actualVideoBytes, estimatedMidpointBytes);
    };
    return port;
}

} // namespace playback::exporting

#pragma once

#include "playback/core/runtime/OfflineTickGate.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/models/Track.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace playback::ports {
class IReplaySession;
}

namespace playback::runtime {
using core::runtime::OfflineReplayTickPacing;
}

namespace playback::exporting {

class OfflineRenderBoundary;

struct AudioExportBeginResult {
    bool        ok{false};
    std::string errorMessage;
};

struct AudioExportCaptureOutcome {
    bool                  ok{false};
    std::filesystem::path sidecarPath;
    std::string           errorMessage;
};

// Platform calls ReplayExportDriver makes. Null functions are unbound.
struct ExportDriverPlatformPort {
    std::function<bool()> isIdleDetectionGuardInstalled;

    std::function<bool(bool)> hookOfflineRenderClock;
    std::function<bool()>     isOfflineRenderClockInstalled;
    std::function<bool()>     isOfflineRenderClockAvailable; // Installed or installable, without changing state.
    std::function<void(bool)> setExportThrottlingDisabled;

    std::function<runtime::OfflineReplayTickPacing()> takeOfflineReplayTickPacing;

    std::function<void(bool)> applyExportEcoMode;

    std::function<bool()>                                        isGameAudioCaptureAvailable;
    std::function<AudioExportBeginResult(ExportSettings const&)> exportBegin;
    std::function<void()>                                        finalizeSidecar;
    std::function<std::filesystem::path()>                       sidecarPath;
    std::function<AudioExportCaptureOutcome()>                   captureOutcome;
    std::function<void()>                                        exportEnd;

    std::function<
        bool(std::filesystem::path const&, std::filesystem::path const&, ExportContainer, AudioCodec, uint32_t)>
        muxAudioIntoVideo;

    std::function<bool(
        CompiledExportPlan const&,
        std::vector<state::editing::model::AudioTrack> const&,
        std::filesystem::path const&,
        std::filesystem::path const&
    )>
        mixExternalAudioForExport;

    // Builds the render boundary for the session that will drive it. Null leaves the renderer unavailable.
    std::function<std::unique_ptr<OfflineRenderBoundary>(ports::IReplaySession&)> makeRenderBoundary;

    // Persist measured export stats. Null skips the write; the Windows binding records into the user preset store.
    std::function<void(uint64_t workPixels, double wallSeconds)> recordExportThroughput;
    std::function<void(std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes)>
        recordExportSize;
};

} // namespace playback::exporting

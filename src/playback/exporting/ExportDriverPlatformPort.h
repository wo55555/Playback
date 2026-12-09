#pragma once

#include "playback/exporting/ExportTypes.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/state/editing/models/Track.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <vector>

namespace playback::exporting {

// Platform calls ReplayExportDriver makes. Null functions are unbound.
struct ExportDriverPlatformPort {
    std::function<bool()> isIdleDetectionGuardInstalled;

    std::function<bool(bool)> hookOfflineRenderClock;
    std::function<bool()>     isOfflineRenderClockInstalled;

    std::function<runtime::OfflineReplayTickPacing()> takeOfflineReplayTickPacing;

    std::function<void(bool)> applyExportEcoMode;

    std::function<void(ExportSettings const&)> exportBegin;
    std::function<void()>                      finalizeSidecar;
    std::function<std::filesystem::path()>     sidecarPath;
    std::function<void()>                      exportEnd;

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
};

// Windows binding. Defined only in the Windows build of the exporting layer.
[[nodiscard]] ExportDriverPlatformPort makeWindowsExportDriverPlatformPort();

} // namespace playback::exporting

#pragma once

#include "playback/exporting/ExportTypes.h"

#include <string>
#include <string_view>

namespace playback::exporting {

// "1080p 60 FPS · H.265 · NVENC". Standard heights become 4K / 1440p / 1080p / 720p, others "W×H". A software
// encoder shows softwareLabel (the summarySoftware lang key) when given, otherwise the codec alone.
[[nodiscard]] std::string exportSummary(
    ExportSettings const& settings,
    std::string_view      resolvedEncoderName,
    std::string_view      softwareLabel = {}
);
[[nodiscard]] std::string resolutionLabel(uint32_t width, uint32_t height);
[[nodiscard]] char const* codecDisplayName(ExportVideoCodec codec);
[[nodiscard]] char const* summarySoftwareLangKey();

} // namespace playback::exporting

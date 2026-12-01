#pragma once

#include "playback/exporting/ExportTypes.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace playback::exporting {

struct ByteRange {
    uint64_t low{};
    uint64_t high{};
};

// Measured on this machine from finished exports.
struct ExportStats {
    // Output pixels x ssaa^2 of every rendered frame (warm-up and extra renders included) per wall-clock second.
    std::optional<double> pixelsPerSecond;
    uint32_t              samples{};
    // Actual video bytes / estimated midpoint, blended over finished exports; keyed by videoCodecName().
    std::map<std::string, double, std::less<>> sizeCorrection;
};

// encoderName is the resolved FFmpeg encoder; empty or unknown is treated as the software encoder of the codec.
// Includes the muxed audio track, or the sidecar WAV for containers that keep audio outside the video.
// With stats, the video part is scaled by the codec's learned size correction.
[[nodiscard]] ByteRange estimateOutputBytes(
    ExportSettings const& settings,
    uint64_t              frameCount,
    std::string_view      encoderName,
    ExportStats const*    stats = nullptr
);
// The middle of the video stream's estimate without audio or correction; what a finished export is compared with.
[[nodiscard]] uint64_t
estimateVideoMidpointBytes(ExportSettings const& settings, uint64_t frameCount, std::string_view encoderName);
// The learned factor for the codec, 1 when nothing was measured; always within 0.25..4.
[[nodiscard]] double sizeCorrection(ExportStats const& stats, ExportVideoCodec codec);
// Blends one measured ratio into the previous factor, clamped to 0.25..4.
[[nodiscard]] double blendSizeCorrection(std::optional<double> previous, double ratio);

// The render work of an export, in the unit ExportStats::pixelsPerSecond counts.
[[nodiscard]] uint64_t exportWorkPixels(ExportSettings const& settings, uint64_t frameCount);
// nullopt until an export has been measured, so the UI can say the time is known after the first export.
[[nodiscard]] std::optional<double>
estimateDurationSeconds(ExportSettings const& settings, uint64_t frameCount, ExportStats const& stats);

// Plain numbers with a unit, such as "8 MB", "1.2 GB" or "6-9 MB"; no approximation sign. The UI wraps the text in
// the estimateApprox lang key ("≈ {}" / "约 {}").
[[nodiscard]] std::string formatBytes(uint64_t bytes);
[[nodiscard]] std::string formatByteRange(ByteRange range);
// Lang keys under playback.refactorEditor.export.
[[nodiscard]] char const* estimateApproxLangKey();
[[nodiscard]] char const* estimateTimeUnknownLangKey();

} // namespace playback::exporting

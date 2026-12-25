#pragma once

#include "playback/exporting/EncoderCatalog.h"

#include <optional>

namespace playback::exporting {

// Starts the one-time encoder check of the bundled ffmpeg on a background thread. Safe to call from any thread.
void startEncoderDetection();

// Requests cancellation without waiting for the current encoder probe.
void stopEncoderDetection();

// Call outside the loader lock before unloading. Detection can be started again after shutdown.
void shutdownEncoderDetection() noexcept;

// The detected encoders, or nothing while detection is still running. Starts detection on first use; never blocks.
[[nodiscard]] std::optional<EncoderCapabilities> detectedEncoderCapabilities();

// The detected encoders, or the software encoders the bundled build always ships while detection is unfinished.
[[nodiscard]] EncoderCapabilities encoderCapabilitiesOrSoftware();

using DetectedEncoderCapabilitiesFn   = std::optional<EncoderCapabilities> (*)();
using EncoderCapabilitiesOrSoftwareFn = EncoderCapabilities (*)();

// Registers platform-specific encoder detection probes for playback_core dispatch.
void setEncoderDetectionProbes(
    DetectedEncoderCapabilitiesFn   detectedFn,
    EncoderCapabilitiesOrSoftwareFn orSoftwareFn
) noexcept;

} // namespace playback::exporting

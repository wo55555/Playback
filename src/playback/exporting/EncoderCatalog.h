#pragma once

#include "playback/exporting/ExportTypes.h"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace playback::exporting {

// FFmpeg encoder names that passed the runtime check of the bundled ffmpeg.exe.
struct EncoderCapabilities {
    std::set<std::string> encoders;

    [[nodiscard]] bool has(std::string_view name) const { return encoders.contains(std::string(name)); }
};

enum class ExportEncoderIssue : uint8_t {
    IncompatibleCodec  = 0,
    AlphaUnsupported   = 1,
    EncoderUnavailable = 2,
    QualityUnsupported = 3,
    AudioIncompatible  = 4,
};

// Lang key under playback.refactorEditor.export, and the English text the plan compiler reports.
[[nodiscard]] char const* encoderIssueLangKey(ExportEncoderIssue issue);
[[nodiscard]] char const* encoderIssueMessage(ExportEncoderIssue issue);

// Maps the legacy MP4 / PNG sequence choice onto container and codec, keeping format in sync.
void applyLegacyExportFormat(ExportSettings& settings, ExportFormat format);

[[nodiscard]] bool                          containerSupportsCodec(ExportContainer container, ExportVideoCodec codec);
[[nodiscard]] std::vector<ExportVideoCodec> codecsForContainer(ExportContainer container);
[[nodiscard]] ExportVideoCodec              defaultCodecForContainer(ExportContainer container);
// Empty for a PNG sequence, which is written into a folder.
[[nodiscard]] char const* containerExtension(ExportContainer container);
// Short lowercase names for log lines.
[[nodiscard]] char const* containerName(ExportContainer container);
[[nodiscard]] char const* videoCodecName(ExportVideoCodec codec);
[[nodiscard]] char const* backendName(ExportEncoderBackend backend);
[[nodiscard]] char const* qualityName(ExportQuality quality);
[[nodiscard]] bool        supportsAlpha(ExportContainer container, ExportVideoCodec codec);

// Empty for GIF and PNG sequences: their audio stays a sidecar WAV instead of being muxed.
[[nodiscard]] std::vector<AudioCodec> audioCodecsForContainer(ExportContainer container);
[[nodiscard]] bool                    containerMuxesAudio(ExportContainer container);
[[nodiscard]] bool                    supportsAudio(ExportContainer container, AudioCodec codec);
struct AvKeyValueOption {
    std::string key;
    std::string value;

    bool operator==(AvKeyValueOption const&) const = default;
};

struct VideoEncoderPlan {
    std::string                   encoderName;
    std::string                   muxerName;
    std::string                   pixelFormatName;
    bool                          padToEven{false};
    std::optional<int>            profile;
    std::optional<int64_t>        bitRate;
    std::vector<AvKeyValueOption> codecOptions;
    std::vector<AvKeyValueOption> muxerOptions;
};

struct AudioEncoderPlan {
    std::string                   encoderName;
    std::string                   muxerName;
    bool                          experimental{false};
    std::optional<int64_t>        bitRate;
    std::vector<AvKeyValueOption> muxerOptions;
};

// Output-side arguments of the audio mux pass: video copy, audio codec, bitrate and container flags.
[[nodiscard]] std::vector<std::string>
buildAudioMuxArgs(ExportContainer container, AudioCodec codec, uint32_t bitrateKbps);
[[nodiscard]] AudioEncoderPlan buildAudioEncoderPlan(ExportContainer container, AudioCodec codec, uint32_t bitrateKbps);

// The FFmpeg encoder a backend uses for a codec, or empty when that backend has none.
[[nodiscard]] char const*          encoderNameFor(ExportVideoCodec codec, ExportEncoderBackend backend);
[[nodiscard]] ExportEncoderBackend backendOfEncoder(std::string_view encoderName);

// Empty when nothing usable is available. Alpha only survives the software encoders.
[[nodiscard]] std::string resolveEncoder(
    ExportVideoCodec           codec,
    ExportEncoderBackend       backend,
    EncoderCapabilities const& caps,
    bool                       alpha = false
);
// Concrete backends with a detected encoder for the codec, in Auto preference order; Auto itself is not listed.
[[nodiscard]] std::vector<ExportEncoderBackend>
availableBackends(ExportVideoCodec codec, EncoderCapabilities const& caps);
// Empty when the encoder has a single fixed quality (GIF, PNG) and the selector should be hidden.
[[nodiscard]] std::vector<ExportQuality> supportedQualities(ExportVideoCodec codec, std::string_view encoderName);

// Output-side arguments: codec, speed preset, quality, pad filter, pixel format and container flags.
[[nodiscard]] std::vector<std::string>
                               buildVideoEncodeArgs(ExportSettings const& settings, std::string_view encoderName);
[[nodiscard]] VideoEncoderPlan buildVideoEncoderPlan(ExportSettings const& settings, std::string_view encoderName);
[[nodiscard]] std::string qualityParamLabel(std::string_view encoderName, ExportQuality quality, bool alpha = false);

// hasExternalAudioTracks: the project has playable external audio, so externalAudio will put audio in the output.
[[nodiscard]] std::vector<ExportEncoderIssue>
validate(ExportSettings const& settings, EncoderCapabilities const& caps, bool hasExternalAudioTracks = false);
// Before encoder detection finishes: only checks that do not depend on which encoders are installed.
[[nodiscard]] std::vector<ExportEncoderIssue>
validate(ExportSettings const& settings, bool hasExternalAudioTracks = false);

} // namespace playback::exporting

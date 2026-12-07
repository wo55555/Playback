#pragma once

#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportTypes.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace playback::exporting {

enum class NormalizeChange : uint8_t {
    VideoCodec            = 0,
    Backend               = 1,
    AudioCodec            = 2,
    Quality               = 3,
    TransparentBackground = 4,
};

// Brings the other settings back in line after the user changed one of them, and keeps format in sync with the
// container. Without caps the quality is checked against the software encoder (or the chosen backend's encoder).
// The codecs the user picked (or the applied preset set). A container that cannot hold one switches to its default,
// and the next container that can hold it again gets it back. An audio codec nobody picked follows the container's
// default.
struct CodecChoice {
    std::optional<ExportVideoCodec> video;
    std::optional<AudioCodec>       audio;
    // The same for the encoder backend: one a codec cannot use falls back to Auto, and the next codec that has an
    // encoder for it on this machine gets it back.
    std::optional<ExportEncoderBackend> encoder;
};

std::vector<NormalizeChange> normalizeSettings(
    ExportSettings&            settings,
    EncoderCapabilities const* caps   = nullptr,
    CodecChoice const*         choice = nullptr
);

// Lang key under playback.refactorEditor.export for the short note shown after a change.
[[nodiscard]] char const* normalizeChangeLangKey(NormalizeChange change);

} // namespace playback::exporting

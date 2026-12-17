#pragma once

#include "playback/exporting/ExportTypes.h"

#include <filesystem>
#include <system_error>

// Second-pass ffmpeg muxer: combines the finished video with the captured sidecar WAV. No FMOD dependency.
namespace playback::audio::exportmux {

// Publish a completed sibling without replacing an existing directory entry. The caller still owns the source.
bool publishNewOutput(std::filesystem::path const& source, std::filesystem::path const& output, std::error_code& ec);

// The input video and WAV remain caller-owned. Only the finalized mux is exposed at outputPath.
bool muxToNewOutput(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    std::filesystem::path const& outputPath,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
);

// Mux `videoPath` (silent video in `container`) with `sidecarWav` into the same container with an audio track,
// replacing videoPath only after both streams are written and the output is finalized. The caller owns sidecarWav
// and is responsible for its cleanup on success. On failure the silent video and sidecar are kept.
bool muxAudioIntoVideo(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
);

} // namespace playback::audio::exportmux

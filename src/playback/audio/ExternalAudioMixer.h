#pragma once

#include "playback/audio/ExternalAudioCache.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/models/Track.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace playback::audio::external {

using AudioAssetLoaderFn = std::function<std::shared_ptr<DecodedAudioAsset const>(std::string const&)>;

[[nodiscard]] double effectiveAudioClipDurationSeconds(
    state::editing::model::AudioClip const& clip,
    DecodedAudioAsset const*                asset
) noexcept;

[[nodiscard]] bool hasPlayableExternalAudio(std::vector<state::editing::model::AudioTrack> const& tracks) noexcept;

[[nodiscard]] bool mixExternalAudioForExportWithLoader(
    exporting::CompiledExportPlan const&                  plan,
    std::vector<state::editing::model::AudioTrack> const& tracks,
    std::filesystem::path const&                          gameAudioSidecarWav,
    std::filesystem::path const&                          outputWavPath,
    AudioAssetLoaderFn const&                             loader
);

[[nodiscard]] bool mixExternalAudioForExport(
    exporting::CompiledExportPlan const&                  plan,
    std::vector<state::editing::model::AudioTrack> const& tracks,
    std::filesystem::path const&                          gameAudioSidecarWav,
    std::filesystem::path const&                          outputWavPath
);

} // namespace playback::audio::external

#pragma once

#include "playback/ports/AudioFileDecoder.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace playback::audio::external {

// Decodes an audio file in-process via libavformat/libavcodec/libswresample into
// interleaved 48 kHz stereo float32 PCM. Returns std::nullopt on success, or an
// error message on failure (leaving outPcmInterleaved empty).
[[nodiscard]] std::optional<std::string> decodeAudioFileTo48kStereoFloat(
    std::filesystem::path const& filePath,
    std::vector<float>&          outPcmInterleaved,
    uint64_t                     maxFramesAt48k
);

class AvAudioFileDecoder final : public ports::IAudioFileDecoder {
public:
    [[nodiscard]] std::optional<std::string> decodeFile(
        std::filesystem::path const& filePath,
        ports::DecodedPcmStream&     outStream,
        uint64_t                     maxFramesAt48k
    ) const override;
};

} // namespace playback::audio::external

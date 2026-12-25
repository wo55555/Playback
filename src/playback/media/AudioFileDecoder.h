#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace playback::media {

struct DecodedPcmStream {
    uint32_t           sampleRate{0};
    uint16_t           channels{0};
    std::vector<float> pcmInterleaved;
};

// Decodes an audio file into interleaved float PCM. Returns std::nullopt on success, or an error message.
[[nodiscard]] std::optional<std::string>
decodeFile(std::filesystem::path const& filePath, DecodedPcmStream& outStream, uint64_t maxFramesAt48k);
} // namespace playback::media

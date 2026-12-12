#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace playback::ports {

struct DecodedPcmStream {
    uint32_t           sampleRate{0};
    uint16_t           channels{0};
    std::vector<float> pcmInterleaved;
};

// Narrow platform audio file decoder port keeping shared audio decoding free of OS/media APIs.
class IAudioFileDecoder {
public:
    virtual ~IAudioFileDecoder() = default;

    // Decodes an audio file into interleaved float PCM. Returns std::nullopt on success, or an error message.
    [[nodiscard]] virtual std::optional<std::string>
    decodeFile(std::filesystem::path const& filePath, DecodedPcmStream& outStream, uint64_t maxFramesAt48k) const = 0;
};

void setAudioFileDecoder(IAudioFileDecoder* decoder) noexcept;

[[nodiscard]] bool hasAudioFileDecoder() noexcept;

[[nodiscard]] IAudioFileDecoder* tryAudioFileDecoder() noexcept;

// Returns the active audio file decoder backend, or a fallback stub that reports unavailability.
[[nodiscard]] IAudioFileDecoder& audioFileDecoder() noexcept;

} // namespace playback::ports

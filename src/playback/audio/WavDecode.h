#pragma once

#include "playback/audio/ExternalAudioCache.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace playback::audio::external {

inline constexpr uint64_t MaxDecodedFrames = uint64_t{DecodedAudioAsset::SampleRate} * 1800ULL;

enum class WavSampleEncoding { Pcm, IeeeFloat };

struct WavFormat {
    WavSampleEncoding encoding{WavSampleEncoding::Pcm};
    uint16_t          numChannels{0};
    uint32_t          sampleRate{0};
    uint16_t          blockAlign{0};
    uint16_t          bitsPerSample{0};
};

enum class WavDecodeStatus { Ok, NotWav, UnsupportedForFfmpeg, Failed };

struct WavDecodeOutcome {
    WavDecodeStatus status{WavDecodeStatus::Failed};
    std::string     errorMessage;
};

[[nodiscard]] float sanitizeSample(float value) noexcept;

// Interleaved raw frames -> stereo float [-1, 1]. Channels beyond the second are ignored; mono is duplicated.
void decodeRawPcmToStereo(uint8_t const* rawBytes, size_t frameCount, WavFormat const& fmt, float* outStereo) noexcept;

[[nodiscard]] std::vector<uint8_t> buildPeakEnvelope(std::vector<float> const& pcmInterleaved);

void finalizeDecodedAsset(DecodedAudioAsset& asset);

// Parse a complete WAV container already in memory. Does not read files.
// On Ok, asset PCM / duration / peak envelope are filled and state is Ready.
// On any other status, asset PCM is left empty (or cleared) and state is unchanged.
[[nodiscard]] WavDecodeOutcome decodeWavBytes(std::span<std::byte const> bytes, DecodedAudioAsset& asset);

} // namespace playback::audio::external

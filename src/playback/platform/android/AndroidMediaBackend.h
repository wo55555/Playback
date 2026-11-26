#pragma once

#include "playback/ports/MediaBackend.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace playback::platform::android {

class AndroidImageCodec final : public ports::IImageCodec {
public:
    [[nodiscard]] bool decodePng(
        std::span<uint8_t const> pngBytes,
        ports::ImageBuffer&      outImage,
        uint32_t                 maxDimension = 0,
        uint32_t                 maxOutWidth  = 0,
        uint32_t                 maxOutHeight = 0
    ) override;

    [[nodiscard]] bool encodePng(
        ports::ImageBuffer const& image,
        uint32_t                  rowPitch,
        std::vector<uint8_t>&     outPngBytes
    ) override;

    [[nodiscard]] bool encodePngToFile(
        std::filesystem::path const& outputPath,
        ports::ImageBuffer const&    image,
        uint32_t                     rowPitch
    ) override;
};

class AndroidVideoEncoder final : public ports::IVideoEncoder {
public:
    [[nodiscard]] bool open(ports::VideoEncoderConfig const& config) override;
    [[nodiscard]] bool writeFrame(
        std::span<std::byte const> pixels,
        uint32_t                   width,
        uint32_t                   height,
        uint32_t                   rowPitch,
        int64_t                    ptsNumerator,
        int64_t                    ptsDenominator
    ) override;
    [[nodiscard]] bool finish() override;
    void               cancel() override;
};

class AndroidAudioDecoder final : public ports::IAudioDecoder {
public:
    [[nodiscard]] bool decodeFile(
        std::filesystem::path const& path,
        ports::DecodedPcmAudio&      outAudio,
        std::string&                 outError
    ) override;
};

class AndroidAudioMuxer final : public ports::IAudioMuxer {
public:
    [[nodiscard]] bool muxIntoMp4(
        std::filesystem::path const& videoPath,
        std::filesystem::path const& audioWavPath,
        ports::AudioMuxConfig const& config
    ) override;
};

class AndroidAudioPreviewOutput final : public ports::IAudioPreviewOutput {
public:
    [[nodiscard]] bool open(uint32_t sampleRate, uint32_t channels) override;
    void               close() override;
    void               stop() override;
    void               setVolume(float volume) override;
    bool               writeInterleavedPcm16(std::span<int16_t const> samples) override;
};

class AndroidMediaBackend final : public ports::IMediaBackend {
public:
    AndroidMediaBackend()           = default;
    ~AndroidMediaBackend() override = default;

    [[nodiscard]] ports::IImageCodec*                         imageCodec() override;
    [[nodiscard]] std::unique_ptr<ports::IVideoEncoder>       createVideoEncoder() override;
    [[nodiscard]] std::unique_ptr<ports::IAudioDecoder>       createAudioDecoder() override;
    [[nodiscard]] std::unique_ptr<ports::IAudioMuxer>         createAudioMuxer() override;
    [[nodiscard]] std::unique_ptr<ports::IAudioPreviewOutput> createAudioPreview() override;

private:
    AndroidImageCodec mImageCodec;
};

} // namespace playback::platform::android

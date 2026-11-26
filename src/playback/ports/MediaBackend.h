#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace playback::ports {

struct ImageBuffer {
    uint32_t             width{};
    uint32_t             height{};
    uint32_t             channels{4};
    std::vector<uint8_t> pixels;
};

class IImageCodec {
public:
    virtual ~IImageCodec() = default;

    [[nodiscard]] virtual bool decodePng(
        std::span<uint8_t const> pngBytes,
        ImageBuffer&             outImage,
        uint32_t                 maxDimension = 0,
        uint32_t                 maxOutWidth  = 0,
        uint32_t                 maxOutHeight = 0
    ) = 0;

    [[nodiscard]] virtual bool encodePng(
        ImageBuffer const&    image,
        uint32_t              rowPitch,
        std::vector<uint8_t>& outPngBytes
    ) = 0;

    [[nodiscard]] virtual bool encodePngToFile(
        std::filesystem::path const& outputPath,
        ImageBuffer const&           image,
        uint32_t                     rowPitch
    ) = 0;
};

struct VideoEncoderConfig {
    std::filesystem::path outputPath;
    uint32_t              width{1920};
    uint32_t              height{1080};
    int64_t               fpsNumerator{60};
    int64_t               fpsDenominator{1};
    int                   crf{18};
    std::string           preset{"medium"};
};

class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    [[nodiscard]] virtual bool open(VideoEncoderConfig const& config) = 0;
    [[nodiscard]] virtual bool writeFrame(
        std::span<std::byte const> pixels,
        uint32_t                   width,
        uint32_t                   height,
        uint32_t                   rowPitch,
        int64_t                    ptsNumerator,
        int64_t                    ptsDenominator
    ) = 0;
    [[nodiscard]] virtual bool finish() = 0;
    virtual void               cancel() = 0;
};

struct DecodedPcmAudio {
    uint32_t           sampleRate{48000};
    uint32_t           channels{2};
    std::vector<float> interleavedSamples;
};

class IAudioDecoder {
public:
    virtual ~IAudioDecoder() = default;

    [[nodiscard]] virtual bool decodeFile(
        std::filesystem::path const& path,
        DecodedPcmAudio&             outAudio,
        std::string&                 outError
    ) = 0;
};

struct AudioMuxConfig {
    std::string codec{"aac"};
    uint32_t    bitrateKbps{192};
};

class IAudioMuxer {
public:
    virtual ~IAudioMuxer() = default;

    [[nodiscard]] virtual bool muxIntoMp4(
        std::filesystem::path const& videoPath,
        std::filesystem::path const& audioWavPath,
        AudioMuxConfig const&        config
    ) = 0;
};

class IAudioPreviewOutput {
public:
    virtual ~IAudioPreviewOutput() = default;

    [[nodiscard]] virtual bool open(uint32_t sampleRate, uint32_t channels)               = 0;
    virtual void               close()                                                    = 0;
    virtual void               stop()                                                     = 0;
    virtual void               setVolume(float volume)                                    = 0;
    virtual bool               writeInterleavedPcm16(std::span<int16_t const> samples)    = 0;
};

class IMediaBackend {
public:
    virtual ~IMediaBackend() = default;

    [[nodiscard]] virtual IImageCodec*                         imageCodec()         = 0;
    [[nodiscard]] virtual std::unique_ptr<IVideoEncoder>       createVideoEncoder() = 0;
    [[nodiscard]] virtual std::unique_ptr<IAudioDecoder>       createAudioDecoder() = 0;
    [[nodiscard]] virtual std::unique_ptr<IAudioMuxer>         createAudioMuxer()   = 0;
    [[nodiscard]] virtual std::unique_ptr<IAudioPreviewOutput> createAudioPreview() = 0;
};

void setMediaBackend(IMediaBackend* backend) noexcept;

[[nodiscard]] IMediaBackend* tryMediaBackend() noexcept;

} // namespace playback::ports

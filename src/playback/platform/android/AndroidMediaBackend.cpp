#include "playback/platform/android/AndroidMediaBackend.h"

#include "playback/platform/common/StbImageCodec.h"
#include "playback/ports/PlatformHost.h"

#include <utility>

namespace playback::platform::android {

bool AndroidImageCodec::decodePng(
    std::span<uint8_t const> pngBytes,
    ports::ImageBuffer&      outImage,
    uint32_t                 maxDimension,
    uint32_t                 maxOutWidth,
    uint32_t                 maxOutHeight
) {
    common::DecodedRgbaImage decoded{};
    if (!common::decodePngToRgba(pngBytes, decoded, maxDimension, maxOutWidth, maxOutHeight)) {
        outImage = {};
        return false;
    }

    outImage.width    = decoded.width;
    outImage.height   = decoded.height;
    outImage.channels = 4;
    outImage.pixels   = std::move(decoded.rgba);
    return true;
}

bool AndroidImageCodec::encodePng(
    ports::ImageBuffer const& image,
    uint32_t                  rowPitch,
    std::vector<uint8_t>&     outPngBytes
) {
    if (image.channels != 4 || image.pixels.empty()) {
        outPngBytes.clear();
        return false;
    }
    return common::encodeRgbaPngToMemory(image.width, image.height, image.pixels.data(), rowPitch, outPngBytes);
}

bool AndroidImageCodec::encodePngToFile(
    std::filesystem::path const& outputPath,
    ports::ImageBuffer const&    image,
    uint32_t                     rowPitch
) {
    if (image.channels != 4 || image.pixels.empty()) {
        return false;
    }
    return common::encodeRgbaPngToFile(outputPath, image.width, image.height, image.pixels.data(), rowPitch);
}

bool AndroidVideoEncoder::open(ports::VideoEncoderConfig const& config) {
    (void)config;
    // TODO(android-phase4): implement hardware H.264/HEVC encoding using NDK AMediaCodec + AMediaMuxer.
    ports::logWarn("TODO(android-phase4): AndroidVideoEncoder::open (AMediaCodec + AMediaMuxer) is not implemented yet");
    return false;
}

bool AndroidVideoEncoder::writeFrame(
    std::span<std::byte const> pixels,
    uint32_t                   width,
    uint32_t                   height,
    uint32_t                   rowPitch,
    int64_t                    ptsNumerator,
    int64_t                    ptsDenominator
) {
    (void)pixels;
    (void)width;
    (void)height;
    (void)rowPitch;
    (void)ptsNumerator;
    (void)ptsDenominator;
    // TODO(android-phase4): upload RGBA frame to AMediaCodec input surface / NV12 input buffer.
    return false;
}

bool AndroidVideoEncoder::finish() {
    // TODO(android-phase4): drain AMediaCodec EOS and finalize AMediaMuxer MP4 output.
    return false;
}

void AndroidVideoEncoder::cancel() {
    // TODO(android-phase4): stop/release AMediaCodec & AMediaMuxer and remove partial output file.
    ports::logDebug("TODO(android-phase4): AndroidVideoEncoder::cancel");
}

bool AndroidAudioDecoder::decodeFile(
    std::filesystem::path const& path,
    ports::DecodedPcmAudio&      outAudio,
    std::string&                 outError
) {
    (void)path;
    outAudio = {};
    // TODO(android-phase4): implement audio file decoding using NDK AMediaExtractor + AMediaCodec.
    outError = "TODO(android-phase4): AndroidAudioDecoder (AMediaExtractor + AMediaCodec) is not implemented yet";
    ports::logWarn("{}", outError);
    return false;
}

bool AndroidAudioMuxer::muxIntoMp4(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& audioWavPath,
    ports::AudioMuxConfig const& config
) {
    (void)videoPath;
    (void)audioWavPath;
    (void)config;
    // TODO(android-phase4): encode PCM WAV to AAC via AMediaCodec and remux tracks via AMediaMuxer.
    ports::logWarn("TODO(android-phase4): AndroidAudioMuxer::muxIntoMp4 (AMediaMuxer) is not implemented yet");
    return false;
}

bool AndroidAudioPreviewOutput::open(uint32_t sampleRate, uint32_t channels) {
    (void)sampleRate;
    (void)channels;
    // TODO(android-phase4): open low-latency PCM16 stream via AAudio / Oboe.
    ports::logWarn("TODO(android-phase4): AndroidAudioPreviewOutput::open (AAudio/Oboe) is not implemented yet");
    return false;
}

void AndroidAudioPreviewOutput::close() {
    // TODO(android-phase4): close AAudio / Oboe stream.
}

void AndroidAudioPreviewOutput::stop() {
    // TODO(android-phase4): requestStop / flush AAudio / Oboe stream.
}

void AndroidAudioPreviewOutput::setVolume(float volume) {
    (void)volume;
    // TODO(android-phase4): apply gain scaling to AAudio / Oboe PCM callback.
}

bool AndroidAudioPreviewOutput::writeInterleavedPcm16(std::span<int16_t const> samples) {
    (void)samples;
    // TODO(android-phase4): push interleaved PCM16 frames to AAudio / Oboe ring buffer.
    return false;
}

ports::IImageCodec* AndroidMediaBackend::imageCodec() { return &mImageCodec; }

std::unique_ptr<ports::IVideoEncoder> AndroidMediaBackend::createVideoEncoder() {
    return std::make_unique<AndroidVideoEncoder>();
}

std::unique_ptr<ports::IAudioDecoder> AndroidMediaBackend::createAudioDecoder() {
    return std::make_unique<AndroidAudioDecoder>();
}

std::unique_ptr<ports::IAudioMuxer> AndroidMediaBackend::createAudioMuxer() {
    return std::make_unique<AndroidAudioMuxer>();
}

std::unique_ptr<ports::IAudioPreviewOutput> AndroidMediaBackend::createAudioPreview() {
    return std::make_unique<AndroidAudioPreviewOutput>();
}

} // namespace playback::platform::android

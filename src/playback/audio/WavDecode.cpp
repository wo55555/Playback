#include "playback/audio/WavDecode.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace playback::audio::external {

namespace {

constexpr size_t FramesPerBucket = DecodedAudioAsset::SampleRate / DecodedAudioAsset::PeaksPerSecond;
constexpr size_t WavChunkFrames  = 16384;

uint16_t readU16LE(uint8_t const* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32LE(uint8_t const* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t readI24LE(uint8_t const* p) noexcept {
    uint32_t const raw =
        static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16);
    if ((raw & 0x00800000U) != 0U) {
        return static_cast<int32_t>(raw | 0xFF000000U);
    }
    return static_cast<int32_t>(raw);
}

float decodeSample(uint8_t const* ptr, WavSampleEncoding encoding, uint16_t bitsPerSample) noexcept {
    if (encoding == WavSampleEncoding::IeeeFloat) {
        if (bitsPerSample == 32) {
            float value = 0.0f;
            std::memcpy(&value, ptr, sizeof(value));
            return sanitizeSample(value);
        }
        return 0.0f;
    }

    switch (bitsPerSample) {
    case 8: {
        int const centered = static_cast<int>(ptr[0]) - 128;
        return std::clamp(static_cast<float>(centered) / 128.0f, -1.0f, 1.0f);
    }
    case 16: {
        int16_t const s = static_cast<int16_t>(readU16LE(ptr));
        return std::clamp(static_cast<float>(s) / 32768.0f, -1.0f, 1.0f);
    }
    case 24: {
        int32_t const s = readI24LE(ptr);
        return std::clamp(static_cast<float>(s) / 8388608.0f, -1.0f, 1.0f);
    }
    case 32: {
        int32_t const s = static_cast<int32_t>(readU32LE(ptr));
        return std::clamp(static_cast<float>(static_cast<double>(s) / 2147483648.0), -1.0f, 1.0f);
    }
    default:
        return 0.0f;
    }
}

// Cursor over a fully buffered WAV. Short reads become false, matching ifstream::read failure.
class ByteCursor {
public:
    explicit ByteCursor(std::span<std::byte const> bytes) noexcept : mBytes(bytes) {}

    [[nodiscard]] uint64_t size() const noexcept { return mBytes.size(); }

    [[nodiscard]] bool readAt(uint64_t offset, uint8_t* dst, size_t count) noexcept {
        if (count == 0) return true;
        if (offset > mBytes.size() || count > mBytes.size() - static_cast<size_t>(offset)) {
            return false;
        }
        std::memcpy(dst, mBytes.data() + static_cast<size_t>(offset), count);
        return true;
    }

private:
    std::span<std::byte const> mBytes;
};

} // namespace

float sanitizeSample(float value) noexcept {
    if (!std::isfinite(value)) return 0.0f;
    return std::clamp(value, -1.0f, 1.0f);
}

void decodeRawPcmToStereo(uint8_t const* rawBytes, size_t frameCount, WavFormat const& fmt, float* outStereo) noexcept {
    size_t const bytesPerSample = fmt.bitsPerSample / 8;
    for (size_t i = 0; i < frameCount; ++i) {
        uint8_t const* framePtr = rawBytes + i * fmt.blockAlign;
        float const    left     = decodeSample(framePtr, fmt.encoding, fmt.bitsPerSample);
        float const    right =
            fmt.numChannels >= 2 ? decodeSample(framePtr + bytesPerSample, fmt.encoding, fmt.bitsPerSample) : left;
        outStereo[i * 2]     = left;
        outStereo[i * 2 + 1] = right;
    }
}

std::vector<uint8_t> buildPeakEnvelope(std::vector<float> const& pcmInterleaved) {
    size_t const totalFrames = pcmInterleaved.size() / DecodedAudioAsset::Channels;
    if (totalFrames == 0) return {};

    size_t const         bucketCount = (totalFrames + FramesPerBucket - 1) / FramesPerBucket;
    std::vector<uint8_t> peaks;
    peaks.reserve(bucketCount);

    for (size_t start = 0; start < totalFrames; start += FramesPerBucket) {
        size_t const end  = std::min(start + FramesPerBucket, totalFrames);
        float        peak = 0.0f;
        for (size_t f = start; f < end; ++f) {
            float const l = std::fabs(pcmInterleaved[f * 2]);
            float const r = std::fabs(pcmInterleaved[f * 2 + 1]);
            peak          = std::max(peak, std::max(l, r));
        }
        float const clamped = std::clamp(peak, 0.0f, 1.0f);
        peaks.push_back(static_cast<uint8_t>(std::clamp(std::lround(clamped * 255.0f), 0L, 255L)));
    }
    return peaks;
}

void finalizeDecodedAsset(DecodedAudioAsset& asset) {
    if ((asset.pcmInterleaved.size() % DecodedAudioAsset::Channels) != 0) {
        asset.pcmInterleaved.pop_back();
    }
    uint64_t const frames = asset.frameCount();
    asset.durationSeconds = static_cast<double>(frames) / static_cast<double>(DecodedAudioAsset::SampleRate);
    asset.peakEnvelope    = buildPeakEnvelope(asset.pcmInterleaved);
    asset.state           = AudioLoadState::Ready;
    asset.errorMessage.clear();
}

WavDecodeOutcome decodeWavBytes(std::span<std::byte const> bytes, DecodedAudioAsset& asset) {
    ByteCursor     cursor(bytes);
    uint64_t const fileSize = cursor.size();
    if (fileSize < 12) {
        return {WavDecodeStatus::NotWav, "File is smaller than RIFF header"};
    }

    std::array<uint8_t, 12> riffHeader{};
    if (!cursor.readAt(0, riffHeader.data(), riffHeader.size())) {
        return {WavDecodeStatus::Failed, "Failed to read file header"};
    }
    if (std::memcmp(riffHeader.data(), "RIFF", 4) != 0 || std::memcmp(riffHeader.data() + 8, "WAVE", 4) != 0) {
        return {WavDecodeStatus::NotWav, "Not a RIFF/WAVE container"};
    }

    bool      hasFmt      = false;
    bool      hasData     = false;
    bool      unsupported = false;
    WavFormat fmt{};
    uint64_t  dataOffset = 0;
    uint64_t  dataBytes  = 0;

    static constexpr std::array<uint8_t, 16> kPcmSubFormatGuid =
        {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    static constexpr std::array<uint8_t, 16> kFloatSubFormatGuid =
        {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

    uint64_t offset = 12;
    while (offset + 8 <= fileSize && !(hasFmt && hasData)) {
        std::array<uint8_t, 8> chunkHeader{};
        if (!cursor.readAt(offset, chunkHeader.data(), chunkHeader.size())) {
            return {WavDecodeStatus::Failed, "Truncated WAV chunk header"};
        }
        uint32_t const chunkSize     = readU32LE(chunkHeader.data() + 4);
        uint64_t const payloadOffset = offset + 8;
        uint64_t const remaining     = fileSize - payloadOffset;

        if (std::memcmp(chunkHeader.data(), "fmt ", 4) == 0) {
            if (chunkSize < 16 || chunkSize > remaining) {
                return {WavDecodeStatus::Failed, "Invalid WAV fmt chunk"};
            }
            std::array<uint8_t, 40> fmtBytes{};
            size_t const            toRead = std::min<size_t>(chunkSize, fmtBytes.size());
            if (!cursor.readAt(payloadOffset, fmtBytes.data(), toRead)) {
                return {WavDecodeStatus::Failed, "Failed to read WAV fmt chunk"};
            }

            uint16_t const audioFormat = readU16LE(fmtBytes.data() + 0);
            fmt.numChannels            = readU16LE(fmtBytes.data() + 2);
            fmt.sampleRate             = readU32LE(fmtBytes.data() + 4);
            fmt.blockAlign             = readU16LE(fmtBytes.data() + 12);
            fmt.bitsPerSample          = readU16LE(fmtBytes.data() + 14);

            if (audioFormat == 1) {
                fmt.encoding = WavSampleEncoding::Pcm;
            } else if (audioFormat == 3) {
                fmt.encoding = WavSampleEncoding::IeeeFloat;
            } else if (audioFormat == 0xFFFE) {
                if (chunkSize < 40) {
                    return {WavDecodeStatus::Failed, "Truncated extensible WAV fmt chunk"};
                }
                uint16_t const cbSize = readU16LE(fmtBytes.data() + 16);
                if (cbSize < 22) {
                    return {WavDecodeStatus::Failed, "Invalid extensible WAV cbSize"};
                }
                if (std::memcmp(fmtBytes.data() + 24, kPcmSubFormatGuid.data(), 16) == 0) {
                    fmt.encoding = WavSampleEncoding::Pcm;
                } else if (std::memcmp(fmtBytes.data() + 24, kFloatSubFormatGuid.data(), 16) == 0) {
                    fmt.encoding = WavSampleEncoding::IeeeFloat;
                } else {
                    unsupported = true;
                }
            } else {
                unsupported = true;
            }
            hasFmt = true;
        } else if (std::memcmp(chunkHeader.data(), "data", 4) == 0) {
            if (chunkSize > remaining) {
                return {WavDecodeStatus::Failed, "Truncated WAV data chunk"};
            }
            dataOffset = payloadOffset;
            dataBytes  = chunkSize;
            hasData    = true;
        }

        uint64_t const paddedSize = uint64_t{chunkSize} + (uint64_t{chunkSize} & 1ULL);
        if (paddedSize > remaining) {
            break;
        }
        offset = payloadOffset + paddedSize;
    }

    if (!hasFmt || !hasData) {
        return {WavDecodeStatus::Failed, "Missing fmt or data chunk in WAV"};
    }
    if (fmt.numChannels == 0 || fmt.sampleRate == 0 || fmt.blockAlign == 0 || fmt.bitsPerSample == 0) {
        return {WavDecodeStatus::Failed, "Invalid WAV stream parameters"};
    }
    if (unsupported) {
        return {WavDecodeStatus::UnsupportedForFfmpeg, "Unsupported WAV codec"};
    }
    if (fmt.encoding == WavSampleEncoding::Pcm) {
        if (fmt.bitsPerSample != 8 && fmt.bitsPerSample != 16 && fmt.bitsPerSample != 24 && fmt.bitsPerSample != 32) {
            return {WavDecodeStatus::UnsupportedForFfmpeg, "Unsupported WAV PCM bit depth"};
        }
    } else if (fmt.bitsPerSample != 32) {
        return {WavDecodeStatus::UnsupportedForFfmpeg, "Unsupported WAV IEEE float bit depth"};
    }

    uint32_t const minBlockAlign = uint32_t{fmt.numChannels} * (uint32_t{fmt.bitsPerSample} / 8U);
    if (fmt.blockAlign < minBlockAlign) {
        return {WavDecodeStatus::Failed, "Invalid WAV block alignment"};
    }
    if (dataBytes % fmt.blockAlign != 0) {
        return {WavDecodeStatus::Failed, "Incomplete sample frame in WAV data chunk"};
    }

    uint64_t const inFrames = dataBytes / fmt.blockAlign;
    if (inFrames == 0) {
        finalizeDecodedAsset(asset);
        return {WavDecodeStatus::Ok, {}};
    }

    uint64_t outFrames = inFrames;
    if (fmt.sampleRate != DecodedAudioAsset::SampleRate) {
        double const ratio  = static_cast<double>(DecodedAudioAsset::SampleRate) / static_cast<double>(fmt.sampleRate);
        double const estOut = static_cast<double>(inFrames) * ratio;
        if (!std::isfinite(estOut) || estOut > static_cast<double>(MaxDecodedFrames)) {
            return {WavDecodeStatus::Failed, "Audio duration exceeds maximum decoded frame limit"};
        }
        outFrames = static_cast<uint64_t>(std::llround(estOut));
        if (outFrames == 0) outFrames = 1;
    }
    if (outFrames > MaxDecodedFrames) {
        return {WavDecodeStatus::Failed, "Audio duration exceeds maximum decoded frame limit"};
    }

    size_t const chunkFrameCap = std::max<size_t>(2, std::min<size_t>(WavChunkFrames, 1048576 / fmt.blockAlign));
    asset.pcmInterleaved.resize(static_cast<size_t>(outFrames * DecodedAudioAsset::Channels));

    std::vector<uint8_t> rawBuf(chunkFrameCap * fmt.blockAlign);

    if (fmt.sampleRate == DecodedAudioAsset::SampleRate) {
        uint64_t framesLeft  = inFrames;
        size_t   outFramePos = 0;
        while (framesLeft > 0) {
            size_t const chunkFrames = static_cast<size_t>(std::min<uint64_t>(framesLeft, chunkFrameCap));
            size_t const chunkBytes  = chunkFrames * fmt.blockAlign;
            if (!cursor.readAt(dataOffset + outFramePos * fmt.blockAlign, rawBuf.data(), chunkBytes)) {
                asset.pcmInterleaved.clear();
                return {WavDecodeStatus::Failed, "Unexpected EOF reading WAV audio data"};
            }
            decodeRawPcmToStereo(
                rawBuf.data(),
                chunkFrames,
                fmt,
                asset.pcmInterleaved.data() + outFramePos * DecodedAudioAsset::Channels
            );
            outFramePos += chunkFrames;
            framesLeft  -= chunkFrames;
        }
    } else {
        std::vector<float> srcChunkStereo(chunkFrameCap * DecodedAudioAsset::Channels);
        uint64_t           chunkBase  = 0;
        size_t             chunkCount = 0;

        auto loadChunkAt = [&](uint64_t startFrame) -> bool {
            size_t const toRead = static_cast<size_t>(std::min<uint64_t>(chunkFrameCap, inFrames - startFrame));
            if (toRead == 0) return false;
            size_t const bytesToRead = toRead * fmt.blockAlign;
            if (!cursor.readAt(dataOffset + startFrame * fmt.blockAlign, rawBuf.data(), bytesToRead)) {
                return false;
            }
            decodeRawPcmToStereo(rawBuf.data(), toRead, fmt, srcChunkStereo.data());
            chunkBase  = startFrame;
            chunkCount = toRead;
            return true;
        };

        if (!loadChunkAt(0)) {
            asset.pcmInterleaved.clear();
            return {WavDecodeStatus::Failed, "Unexpected EOF reading WAV audio data"};
        }

        double const step = static_cast<double>(fmt.sampleRate) / static_cast<double>(DecodedAudioAsset::SampleRate);
        for (uint64_t outIdx = 0; outIdx < outFrames; ++outIdx) {
            double const   srcPos = static_cast<double>(outIdx) * step;
            uint64_t const idx0   = std::min(static_cast<uint64_t>(srcPos), inFrames - 1);
            uint64_t const idx1   = std::min(idx0 + 1, inFrames - 1);

            if (idx1 >= chunkBase + chunkCount) {
                if (!loadChunkAt(idx0)) {
                    asset.pcmInterleaved.clear();
                    return {WavDecodeStatus::Failed, "Unexpected EOF resampling WAV audio data"};
                }
            }

            size_t const local0 = static_cast<size_t>(idx0 - chunkBase);
            size_t const local1 = static_cast<size_t>(idx1 - chunkBase);
            float const  frac   = static_cast<float>(srcPos - static_cast<double>(idx0));

            float const l0                       = srcChunkStereo[local0 * 2];
            float const r0                       = srcChunkStereo[local0 * 2 + 1];
            float const l1                       = srcChunkStereo[local1 * 2];
            float const r1                       = srcChunkStereo[local1 * 2 + 1];
            asset.pcmInterleaved[outIdx * 2]     = sanitizeSample(l0 + (l1 - l0) * frac);
            asset.pcmInterleaved[outIdx * 2 + 1] = sanitizeSample(r0 + (r1 - r0) * frac);
        }
    }

    finalizeDecodedAsset(asset);
    return {WavDecodeStatus::Ok, {}};
}

std::optional<std::string> normalizePcmToDecodedAsset(
    std::span<float const> pcmInterleaved,
    uint32_t               sourceSampleRate,
    uint16_t               sourceChannels,
    DecodedAudioAsset&     asset
) {
    if (sourceSampleRate == 0 || sourceChannels == 0) {
        return std::string("Invalid decoded PCM format");
    }

    uint64_t const inFrames = static_cast<uint64_t>(pcmInterleaved.size() / sourceChannels);
    if (inFrames == 0) {
        asset.pcmInterleaved.clear();
        finalizeDecodedAsset(asset);
        return std::nullopt;
    }

    uint64_t outFrames = inFrames;
    if (sourceSampleRate != DecodedAudioAsset::SampleRate) {
        double const ratio = static_cast<double>(DecodedAudioAsset::SampleRate) / static_cast<double>(sourceSampleRate);
        double const estOut = static_cast<double>(inFrames) * ratio;
        if (!std::isfinite(estOut) || estOut > static_cast<double>(MaxDecodedFrames)) {
            return std::string("Audio duration exceeds maximum decoded frame limit");
        }
        outFrames = static_cast<uint64_t>(std::llround(estOut));
        if (outFrames == 0) outFrames = 1;
    }
    if (outFrames > MaxDecodedFrames) {
        return std::string("Audio duration exceeds maximum decoded frame limit");
    }

    asset.pcmInterleaved.resize(static_cast<size_t>(outFrames * DecodedAudioAsset::Channels));

    size_t const srcStride = static_cast<size_t>(sourceChannels);
    if (sourceSampleRate == DecodedAudioAsset::SampleRate) {
        for (uint64_t f = 0; f < inFrames; ++f) {
            size_t const base             = static_cast<size_t>(f) * srcStride;
            float const  left             = sanitizeSample(pcmInterleaved[base]);
            float const  right            = sourceChannels >= 2 ? sanitizeSample(pcmInterleaved[base + 1]) : left;
            size_t const dst              = static_cast<size_t>(f) * DecodedAudioAsset::Channels;
            asset.pcmInterleaved[dst]     = left;
            asset.pcmInterleaved[dst + 1] = right;
        }
    } else {
        double const step = static_cast<double>(sourceSampleRate) / static_cast<double>(DecodedAudioAsset::SampleRate);
        for (uint64_t outIdx = 0; outIdx < outFrames; ++outIdx) {
            double const   srcPos = static_cast<double>(outIdx) * step;
            uint64_t const idx0   = std::min(static_cast<uint64_t>(srcPos), inFrames - 1);
            uint64_t const idx1   = std::min(idx0 + 1, inFrames - 1);
            float const    frac   = static_cast<float>(srcPos - static_cast<double>(idx0));

            size_t const base0 = static_cast<size_t>(idx0) * srcStride;
            size_t const base1 = static_cast<size_t>(idx1) * srcStride;
            float const  l0    = sanitizeSample(pcmInterleaved[base0]);
            float const  r0    = sourceChannels >= 2 ? sanitizeSample(pcmInterleaved[base0 + 1]) : l0;
            float const  l1    = sanitizeSample(pcmInterleaved[base1]);
            float const  r1    = sourceChannels >= 2 ? sanitizeSample(pcmInterleaved[base1 + 1]) : l1;

            size_t const dst              = static_cast<size_t>(outIdx) * DecodedAudioAsset::Channels;
            asset.pcmInterleaved[dst]     = sanitizeSample(l0 + (l1 - l0) * frac);
            asset.pcmInterleaved[dst + 1] = sanitizeSample(r0 + (r1 - r0) * frac);
        }
    }

    finalizeDecodedAsset(asset);
    return std::nullopt;
}

} // namespace playback::audio::external

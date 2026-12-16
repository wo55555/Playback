#include "playback/audio/WavDecode.h"
#include "playback/ports/AudioFileDecoder.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace playback::audio::external {
namespace {

void appendU16(std::vector<std::byte>& out, uint16_t value) {
    out.push_back(static_cast<std::byte>(value & 0xFF));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFF));
}

void appendU32(std::vector<std::byte>& out, uint32_t value) {
    out.push_back(static_cast<std::byte>(value & 0xFF));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFF));
    out.push_back(static_cast<std::byte>((value >> 16) & 0xFF));
    out.push_back(static_cast<std::byte>((value >> 24) & 0xFF));
}

void appendBytes(std::vector<std::byte>& out, void const* data, size_t count) {
    auto const* bytes = static_cast<std::byte const*>(data);
    out.insert(out.end(), bytes, bytes + count);
}

void appendAscii(std::vector<std::byte>& out, char const* text) { appendBytes(out, text, std::strlen(text)); }

// Minimal PCM/float WAV. fmtChunkSize 16 (classic) or 40 (extensible). Odd data sizes get a pad byte.
std::vector<std::byte> makeWav(
    uint16_t               audioFormat,
    uint16_t               channels,
    uint32_t               sampleRate,
    uint16_t               bitsPerSample,
    std::vector<uint8_t>   pcm,
    uint32_t               fmtChunkSize   = 16,
    std::vector<std::byte> extensibleTail = {},
    bool                   dataBeforeFmt  = false
) {
    uint16_t const         blockAlign = static_cast<uint16_t>(channels * (bitsPerSample / 8));
    std::vector<std::byte> fmt;
    appendU16(fmt, audioFormat);
    appendU16(fmt, channels);
    appendU32(fmt, sampleRate);
    appendU32(fmt, sampleRate * blockAlign);
    appendU16(fmt, blockAlign);
    appendU16(fmt, bitsPerSample);
    fmt.insert(fmt.end(), extensibleTail.begin(), extensibleTail.end());
    while (fmt.size() < fmtChunkSize) fmt.push_back(std::byte{0});
    if (fmt.size() > fmtChunkSize) fmt.resize(fmtChunkSize);

    auto appendChunk = [](std::vector<std::byte>& out, char const* id, std::vector<std::byte> const& payload) {
        appendAscii(out, id);
        appendU32(out, static_cast<uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        if ((payload.size() & 1U) != 0U) out.push_back(std::byte{0});
    };

    std::vector<std::byte> data(pcm.size());
    for (size_t i = 0; i < pcm.size(); ++i) data[i] = static_cast<std::byte>(pcm[i]);

    std::vector<std::byte> body;
    if (dataBeforeFmt) {
        appendChunk(body, "data", data);
        appendChunk(body, "fmt ", fmt);
    } else {
        appendChunk(body, "fmt ", fmt);
        appendChunk(body, "data", data);
    }

    std::vector<std::byte> wav;
    appendAscii(wav, "RIFF");
    appendU32(wav, static_cast<uint32_t>(4 + body.size()));
    appendAscii(wav, "WAVE");
    wav.insert(wav.end(), body.begin(), body.end());
    return wav;
}

std::vector<std::byte> pcmGuidTail(uint16_t formatTag) {
    std::vector<std::byte> tail;
    appendU16(tail, 22); // cbSize
    appendU16(tail, 16); // valid bits
    appendU32(tail, 0);  // channel mask
    appendU16(tail, formatTag);
    appendU16(tail, 0);
    uint8_t const guidRest[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    appendBytes(tail, guidRest, sizeof(guidRest));
    return tail;
}

WavDecodeOutcome decode(std::vector<std::byte> const& wav, DecodedAudioAsset& asset) {
    return decodeWavBytes(wav, asset);
}

TEST(WavDecodeTest, DecodesMono16BitAndDuplicatesChannel) {
    std::vector<uint8_t> pcm = {0x00, 0x00, 0x00, 0x40, 0x00, 0xC0}; // 0, 16384, -16384
    auto const           wav = makeWav(1, 1, 48000, 16, pcm);
    DecodedAudioAsset    asset;
    auto const           result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::Ok);
    EXPECT_EQ(asset.state, AudioLoadState::Ready);
    EXPECT_EQ(asset.frameCount(), 3u);
    EXPECT_NEAR(asset.pcmInterleaved[0], 0.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[1], 0.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[2], 16384.0f / 32768.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[3], 16384.0f / 32768.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[4], -16384.0f / 32768.0f, 1e-6f);
    EXPECT_NEAR(asset.durationSeconds, 3.0 / 48000.0, 1e-12);
}

TEST(WavDecodeTest, DecodesStereo16BitInterleaved) {
    std::vector<uint8_t> pcm = {0xFF, 0x7F, 0x00, 0x80}; // 32767, -32768
    auto const           wav = makeWav(1, 2, 48000, 16, pcm);
    DecodedAudioAsset    asset;
    EXPECT_EQ(decode(wav, asset).status, WavDecodeStatus::Ok);
    EXPECT_EQ(asset.frameCount(), 1u);
    EXPECT_NEAR(asset.pcmInterleaved[0], 32767.0f / 32768.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[1], -1.0f, 1e-6f);
}

TEST(WavDecodeTest, DecodesUnsigned8BitCenteredAtSilence) {
    std::vector<uint8_t> pcm = {128, 255, 0};
    auto const           wav = makeWav(1, 1, 48000, 8, pcm);
    DecodedAudioAsset    asset;
    EXPECT_EQ(decode(wav, asset).status, WavDecodeStatus::Ok);
    EXPECT_EQ(asset.frameCount(), 3u);
    EXPECT_NEAR(asset.pcmInterleaved[0], 0.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[2], 127.0f / 128.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[4], -1.0f, 1e-6f);
}

TEST(WavDecodeTest, Decodes24BitSignExtended) {
    std::vector<uint8_t> pcm = {0x00, 0x00, 0x40, 0x00, 0x00, 0xC0}; // +0x400000, -0x400000
    auto const           wav = makeWav(1, 1, 48000, 24, pcm);
    DecodedAudioAsset    asset;
    EXPECT_EQ(decode(wav, asset).status, WavDecodeStatus::Ok);
    EXPECT_NEAR(asset.pcmInterleaved[0], 0.5f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[2], -0.5f, 1e-6f);
}

TEST(WavDecodeTest, Decodes32BitIeeeFloat) {
    float const          samples[2] = {0.25f, -0.5f};
    std::vector<uint8_t> pcm(sizeof(samples));
    std::memcpy(pcm.data(), samples, sizeof(samples));
    auto const        wav = makeWav(3, 1, 48000, 32, pcm);
    DecodedAudioAsset asset;
    EXPECT_EQ(decode(wav, asset).status, WavDecodeStatus::Ok);
    EXPECT_NEAR(asset.pcmInterleaved[0], 0.25f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[2], -0.5f, 1e-6f);
}

TEST(WavDecodeTest, DecodesExtensiblePcmSubFormat) {
    std::vector<uint8_t> pcm = {0x00, 0x40}; // 16384
    auto const           wav = makeWav(0xFFFE, 1, 48000, 16, pcm, 40, pcmGuidTail(1));
    DecodedAudioAsset    asset;
    EXPECT_EQ(decode(wav, asset).status, WavDecodeStatus::Ok);
    EXPECT_NEAR(asset.pcmInterleaved[0], 16384.0f / 32768.0f, 1e-6f);
}

TEST(WavDecodeTest, RejectsTruncatedHeaderAsNotWav) {
    std::vector<std::byte> wav = {std::byte{'R'}, std::byte{'I'}, std::byte{'F'}, std::byte{'F'}};
    DecodedAudioAsset      asset;
    auto const             result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::NotWav);
    EXPECT_EQ(result.errorMessage, "File is smaller than RIFF header");
    EXPECT_TRUE(asset.pcmInterleaved.empty());
}

TEST(WavDecodeTest, RejectsFmtChunkLargerThanRemaining) {
    std::vector<std::byte> wav;
    appendAscii(wav, "RIFF");
    appendU32(wav, 12);
    appendAscii(wav, "WAVE");
    appendAscii(wav, "fmt ");
    appendU32(wav, 64); // claims 64 bytes, file ends here
    DecodedAudioAsset asset;
    auto const        result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::Failed);
    EXPECT_EQ(result.errorMessage, "Invalid WAV fmt chunk");
}

TEST(WavDecodeTest, AcceptsZeroFramesAsEmptyReadyAsset) {
    auto const        wav = makeWav(1, 2, 48000, 16, {});
    DecodedAudioAsset asset;
    auto const        result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::Ok);
    EXPECT_EQ(asset.state, AudioLoadState::Ready);
    EXPECT_EQ(asset.frameCount(), 0u);
    EXPECT_TRUE(asset.peakEnvelope.empty());
    EXPECT_NEAR(asset.durationSeconds, 0.0, 1e-12);
}

TEST(WavDecodeTest, ClampsDeclaredDataSizeToBytesPresent) {
    // dataBytes = min(declared chunk size, bytes actually present). A header that claims
    // more than the payload does not reject; frames come from the bytes on hand.
    // 1 Hz mono 8-bit, two payload bytes, declared size far above the 30 minute cap.
    std::vector<std::byte> fmt;
    appendU16(fmt, 1);
    appendU16(fmt, 1);
    appendU32(fmt, 1);
    appendU32(fmt, 1);
    appendU16(fmt, 1);
    appendU16(fmt, 8);

    std::vector<std::byte> wav;
    appendAscii(wav, "RIFF");
    appendU32(wav, 0);
    appendAscii(wav, "WAVE");
    appendAscii(wav, "fmt ");
    appendU32(wav, static_cast<uint32_t>(fmt.size()));
    wav.insert(wav.end(), fmt.begin(), fmt.end());
    appendAscii(wav, "data");
    appendU32(wav, static_cast<uint32_t>(MaxDecodedFrames + 1));
    wav.push_back(std::byte{255});
    wav.push_back(std::byte{0});

    DecodedAudioAsset asset;
    auto const        result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::Ok);
    // 2 present bytes / blockAlign 1 = 2 input frames, resampled 1 Hz -> 48000 Hz.
    EXPECT_EQ(asset.frameCount(), static_cast<uint64_t>(std::llround(2.0 * (48000.0 / 1.0))));
    EXPECT_GT(asset.pcmInterleaved[0], 0.9f);
}

TEST(WavDecodeTest, Resamples44100To48000ByLinearLength) {
    std::vector<uint8_t> pcm(441, 128);
    pcm[0]                = 255; // impulse at frame 0 so interpolation is observable
    auto const        wav = makeWav(1, 1, 44100, 8, pcm);
    DecodedAudioAsset asset;
    EXPECT_EQ(decode(wav, asset).status, WavDecodeStatus::Ok);
    uint64_t const expected = static_cast<uint64_t>(std::llround(441.0 * (48000.0 / 44100.0)));
    EXPECT_EQ(asset.frameCount(), expected);
    EXPECT_GT(asset.pcmInterleaved[0], 0.9f);
    EXPECT_LT(asset.pcmInterleaved[2], asset.pcmInterleaved[0]);
}

TEST(WavDecodeTest, BuildsPeakEnvelopeSizeAndValues) {
    std::vector<float> pcm(DecodedAudioAsset::SampleRate / DecodedAudioAsset::PeaksPerSecond * 2 * 2, 0.0f);
    pcm[0]            = 0.5f;
    pcm[1]            = -0.25f;
    size_t const last = pcm.size() - 2;
    pcm[last]         = -1.0f;
    auto const peaks  = buildPeakEnvelope(pcm);
    EXPECT_EQ(peaks.size(), 2u);
    EXPECT_EQ(peaks[0], static_cast<uint8_t>(std::lround(0.5f * 255.0f)));
    EXPECT_EQ(peaks[1], 255);
    EXPECT_TRUE(buildPeakEnvelope({}).empty());
}

TEST(WavDecodeTest, SkipsOddChunkPaddingByte) {
    // fact chunk of 1 byte forces a pad byte before data. Decoder must not treat the pad as a chunk id.
    std::vector<std::byte> fact = {std::byte{0x7F}};
    std::vector<uint8_t>   pcm  = {0x00, 0x40};
    auto                   wav  = makeWav(1, 1, 48000, 16, pcm);
    // Rebuild with an odd fact chunk inserted between fmt and data.
    std::vector<std::byte> fmtPayload;
    appendU16(fmtPayload, 1);
    appendU16(fmtPayload, 1);
    appendU32(fmtPayload, 48000);
    appendU32(fmtPayload, 96000);
    appendU16(fmtPayload, 2);
    appendU16(fmtPayload, 16);
    std::vector<std::byte> data;
    appendBytes(data, pcm.data(), pcm.size());

    std::vector<std::byte> body;
    auto appendChunk = [](std::vector<std::byte>& out, char const* id, std::vector<std::byte> const& payload) {
        appendAscii(out, id);
        appendU32(out, static_cast<uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        if ((payload.size() & 1U) != 0U) out.push_back(std::byte{0});
    };
    appendChunk(body, "fmt ", fmtPayload);
    appendChunk(body, "fact", fact);
    appendChunk(body, "data", data);

    std::vector<std::byte> padded;
    appendAscii(padded, "RIFF");
    appendU32(padded, static_cast<uint32_t>(4 + body.size()));
    appendAscii(padded, "WAVE");
    padded.insert(padded.end(), body.begin(), body.end());

    DecodedAudioAsset asset;
    EXPECT_EQ(decode(padded, asset).status, WavDecodeStatus::Ok);
    EXPECT_EQ(asset.frameCount(), 1u);
    EXPECT_NEAR(asset.pcmInterleaved[0], 16384.0f / 32768.0f, 1e-6f);
}

TEST(WavDecodeTest, DecodesWhenDataChunkPrecedesFmt) {
    std::vector<uint8_t> pcm = {0x00, 0x40};
    auto const           wav = makeWav(1, 1, 48000, 16, pcm, 16, {}, true);
    DecodedAudioAsset    asset;
    auto const           result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::Ok);
    EXPECT_EQ(asset.frameCount(), 1u);
    EXPECT_NEAR(asset.pcmInterleaved[0], 16384.0f / 32768.0f, 1e-6f);
}

TEST(WavDecodeTest, ErrorsWhenFmtChunkIsMissing) {
    std::vector<std::byte> data;
    appendU16(data, 0x4000);
    std::vector<std::byte> body;
    appendAscii(body, "data");
    appendU32(body, static_cast<uint32_t>(data.size()));
    body.insert(body.end(), data.begin(), data.end());

    std::vector<std::byte> wav;
    appendAscii(wav, "RIFF");
    appendU32(wav, static_cast<uint32_t>(4 + body.size()));
    appendAscii(wav, "WAVE");
    wav.insert(wav.end(), body.begin(), body.end());

    DecodedAudioAsset asset;
    auto const        result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::Failed);
    EXPECT_EQ(result.errorMessage, "Missing fmt or data chunk in WAV");
    EXPECT_TRUE(asset.pcmInterleaved.empty());
}

TEST(WavDecodeTest, RejectsUnsupportedFormatForFfmpegFallback) {
    std::vector<uint8_t> pcm = {0x00, 0x00};
    auto const           wav = makeWav(0x0011, 1, 48000, 16, pcm); // IMA ADPCM
    DecodedAudioAsset    asset;
    auto const           result = decode(wav, asset);
    EXPECT_EQ(result.status, WavDecodeStatus::UnsupportedForFfmpeg);
    EXPECT_EQ(result.errorMessage, "Unsupported WAV codec");
}

TEST(WavDecodeTest, DecodesRawPcmToStereoDirectly) {
    uint8_t const raw[4] = {0x00, 0x00, 0xFF, 0x7F};
    WavFormat     fmt;
    fmt.encoding      = WavSampleEncoding::Pcm;
    fmt.numChannels   = 2;
    fmt.sampleRate    = 48000;
    fmt.blockAlign    = 4;
    fmt.bitsPerSample = 16;
    float out[2]      = {};
    decodeRawPcmToStereo(raw, 1, fmt, out);
    EXPECT_NEAR(out[0], 0.0f, 1e-6f);
    EXPECT_NEAR(out[1], 32767.0f / 32768.0f, 1e-6f);
}

TEST(WavDecodeTest, NormalizePcmResamplesMonoAndSanitizesSamples) {
    // 480 frames at 24 kHz = 20 ms -> 960 frames at 48 kHz stereo (2 peak buckets).
    std::vector<float> input(480, 0.25f);
    input[0]   = std::numeric_limits<float>::quiet_NaN();
    input[1]   = 2.5f;
    input[2]   = -3.0f;
    input[100] = 0.5f;

    DecodedAudioAsset asset;
    auto const        err = normalizePcmToDecodedAsset(input, 24000, 1, asset);
    EXPECT_FALSE(err.has_value());
    EXPECT_EQ(asset.state, AudioLoadState::Ready);
    EXPECT_EQ(asset.frameCount(), 960u);
    EXPECT_EQ(asset.pcmInterleaved.size(), 960u * 2u);
    EXPECT_FALSE(asset.peakEnvelope.empty());
    EXPECT_NEAR(asset.durationSeconds, 0.02, 1e-6);

    for (size_t i = 0; i < asset.pcmInterleaved.size(); i += 2) {
        float const left  = asset.pcmInterleaved[i];
        float const right = asset.pcmInterleaved[i + 1];
        EXPECT_TRUE(std::isfinite(left));
        EXPECT_TRUE(std::isfinite(right));
        EXPECT_GE(left, -1.0f);
        EXPECT_LE(left, 1.0f);
        EXPECT_NEAR(left, right, 1e-6f);
    }
    EXPECT_NEAR(asset.pcmInterleaved[0], 0.0f, 1e-6f);
    EXPECT_NEAR(asset.pcmInterleaved[4], 1.0f, 1e-6f);
}

TEST(WavDecodeTest, NormalizePcmRejectsInvalidParameters) {
    std::vector<float> const input = {0.25f, -0.25f};
    DecodedAudioAsset        asset;

    auto const zeroRateErr = normalizePcmToDecodedAsset(input, 0, 1, asset);
    ASSERT_TRUE(zeroRateErr.has_value());
    EXPECT_FALSE(zeroRateErr->empty());

    auto const zeroChanErr = normalizePcmToDecodedAsset(input, 48000, 0, asset);
    ASSERT_TRUE(zeroChanErr.has_value());
    EXPECT_FALSE(zeroChanErr->empty());
}

TEST(WavDecodeTest, LoadAudioFileSyncUsesRegisteredPlatformDecoderForNonWav) {
    struct ScopedTempFile {
        std::filesystem::path path;

        explicit ScopedTempFile(std::string_view tag) {
            static std::atomic<uint64_t> counter{0};
            auto const                   seq   = counter.fetch_add(1, std::memory_order_relaxed) + 1;
            auto const                   ticks = std::chrono::steady_clock::now().time_since_epoch().count();
            path                               = std::filesystem::temp_directory_path()
                 / std::format("pb_wav_decode_test_{}_{}_{}.ogg", tag, ticks, seq);
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << "OggS";
        }

        ~ScopedTempFile() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }

        ScopedTempFile(ScopedTempFile const&)            = delete;
        ScopedTempFile& operator=(ScopedTempFile const&) = delete;
    };

    class ScopedAudioFileDecoder final : public ports::IAudioFileDecoder {
    public:
        explicit ScopedAudioFileDecoder() : mPrevious(ports::tryAudioFileDecoder()) {
            ports::setAudioFileDecoder(this);
        }

        ~ScopedAudioFileDecoder() override { ports::setAudioFileDecoder(mPrevious); }

        ScopedAudioFileDecoder(ScopedAudioFileDecoder const&)            = delete;
        ScopedAudioFileDecoder& operator=(ScopedAudioFileDecoder const&) = delete;

        std::optional<std::string> decodeFile(
            std::filesystem::path const& filePath,
            ports::DecodedPcmStream&     outStream,
            uint64_t                     maxFramesAt48k
        ) const override {
            ++callCount;
            lastPath           = filePath;
            lastMaxFramesAt48k = maxFramesAt48k;
            if (errorToReturn.has_value()) {
                return errorToReturn;
            }
            outStream = streamToReturn;
            return std::nullopt;
        }

        mutable int                   callCount{0};
        mutable std::filesystem::path lastPath;
        mutable uint64_t              lastMaxFramesAt48k{0};
        ports::DecodedPcmStream       streamToReturn;
        std::optional<std::string>    errorToReturn;

    private:
        ports::IAudioFileDecoder* mPrevious{nullptr};
    };

    ScopedTempFile const tempFile("platform_decoder");
    auto const           u8Path = tempFile.path.u8string();
    std::string const    utf8Path(reinterpret_cast<char const*>(u8Path.data()), u8Path.size());

    ScopedAudioFileDecoder fakeDecoder;
    fakeDecoder.streamToReturn.sampleRate     = 24000;
    fakeDecoder.streamToReturn.channels       = 1;
    fakeDecoder.streamToReturn.pcmInterleaved = std::vector<float>(240, 0.5f); // 10 ms at 24 kHz

    auto const asset = loadAudioFileSync(utf8Path);
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(fakeDecoder.callCount, 1);
    EXPECT_EQ(fakeDecoder.lastPath, tempFile.path);
    EXPECT_EQ(fakeDecoder.lastMaxFramesAt48k, MaxDecodedFrames);
    EXPECT_EQ(asset->state, AudioLoadState::Ready);
    EXPECT_EQ(asset->frameCount(), 480u);
    EXPECT_EQ(asset->pcmInterleaved.size(), 480u * 2u);
    EXPECT_NEAR(asset->durationSeconds, 0.01, 1e-6);
    EXPECT_NEAR(asset->pcmInterleaved[0], 0.5f, 1e-6f);
    EXPECT_NEAR(asset->pcmInterleaved[1], 0.5f, 1e-6f);

    fakeDecoder.errorToReturn = std::string("Simulated decoder failure");
    auto const failedAsset    = loadAudioFileSync(utf8Path);
    ASSERT_NE(failedAsset, nullptr);
    EXPECT_EQ(fakeDecoder.callCount, 2);
    EXPECT_EQ(failedAsset->state, AudioLoadState::Failed);
    EXPECT_EQ(failedAsset->errorMessage, "Simulated decoder failure");
}

TEST(WavDecodeTest, LoadAudioFileSyncFailsCleanlyWithoutRegisteredDecoder) {
    struct ScopedNullAudioFileDecoder {
        explicit ScopedNullAudioFileDecoder() noexcept : mPrevious(ports::tryAudioFileDecoder()) {
            ports::setAudioFileDecoder(nullptr);
        }

        ~ScopedNullAudioFileDecoder() noexcept { ports::setAudioFileDecoder(mPrevious); }

        ScopedNullAudioFileDecoder(ScopedNullAudioFileDecoder const&)            = delete;
        ScopedNullAudioFileDecoder& operator=(ScopedNullAudioFileDecoder const&) = delete;

    private:
        ports::IAudioFileDecoder* mPrevious{nullptr};
    };

    static std::atomic<uint64_t> counter{0};
    auto const                   seq   = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    auto const                   ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    auto const                   path =
        std::filesystem::temp_directory_path() / std::format("pb_wav_decode_no_decoder_{}_{}.ogg", ticks, seq);
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "OggS";
    }
    struct Cleanup {
        std::filesystem::path target;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(target, ec);
        }
    } cleanup{path};

    auto const        u8Path = path.u8string();
    std::string const utf8Path(reinterpret_cast<char const*>(u8Path.data()), u8Path.size());

    ScopedNullAudioFileDecoder const nullDecoderGuard;
    auto const                       asset = loadAudioFileSync(utf8Path);
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(asset->state, AudioLoadState::Failed);
    EXPECT_EQ(asset->errorMessage, "Platform audio decoder unavailable");
}

} // namespace
} // namespace playback::audio::external

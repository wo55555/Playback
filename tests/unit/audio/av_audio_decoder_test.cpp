#include "playback/audio/AvAudioDecoder.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/WavDecode.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"
#include "playback/ports/AudioFileDecoder.h"
#include "playback/ports/PcmAudioOutput.h"
#include "playback/ports/ScopedPortRegistration.h"
#include "playback/state/editing/models/EditorStateExt.h"

extern "C" {
#include <libavutil/channel_layout.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "testing/test_framework.h"

namespace playback::audio::external {
namespace {

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(char const* prefix) {
        static std::atomic<uint64_t> counter{0};
        auto const                   tick = std::chrono::steady_clock::now().time_since_epoch().count();
        auto const                   id   = counter.fetch_add(1, std::memory_order_relaxed);
        path                              = std::filesystem::temp_directory_path()
             / (std::string(prefix) + "_" + std::to_string(tick) + "_" + std::to_string(id));
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    ScopedTempDir(ScopedTempDir const&)            = delete;
    ScopedTempDir& operator=(ScopedTempDir const&) = delete;
};

[[nodiscard]] double computeRms(std::vector<float> const& pcm) {
    if (pcm.empty()) {
        return 0.0;
    }
    double sumSq = 0.0;
    for (float const sample : pcm) {
        EXPECT_TRUE(std::isfinite(sample));
        sumSq += static_cast<double>(sample) * static_cast<double>(sample);
    }
    return std::sqrt(sumSq / static_cast<double>(pcm.size()));
}

void writeSineAudioFile(
    std::filesystem::path const& outPath,
    AVCodecID                    codecId,
    int                          sampleRate,
    int                          channels,
    double                       durationSeconds,
    char const*                  muxerName = nullptr
) {
    media::ensureAvLoggingConfigured();
    std::string const utf8Path = core::util::pathToUtf8(outPath);

    AVFormatContext* rawOutCtx = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&rawOutCtx, nullptr, muxerName, utf8Path.c_str()), 0);
    ASSERT_NE(rawOutCtx, nullptr);
    media::AvFormatOutputPtr outCtx(rawOutCtx);

    AVCodec const* encoder = avcodec_find_encoder(codecId);
    ASSERT_NE(encoder, nullptr);

    AVStream* stream = avformat_new_stream(outCtx.get(), nullptr);
    ASSERT_NE(stream, nullptr);

    media::AvCodecContextPtr encCtx(avcodec_alloc_context3(encoder));
    ASSERT_NE(encCtx, nullptr);

    encCtx->sample_rate           = sampleRate;
    encCtx->time_base             = AVRational{1, sampleRate};
    encCtx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    av_channel_layout_default(&encCtx->ch_layout, channels);

    AVSampleFormat const* supportedFmts = nullptr;
    int                   numFmts       = 0;
    if (avcodec_get_supported_config(
            encCtx.get(),
            encoder,
            AV_CODEC_CONFIG_SAMPLE_FORMAT,
            0,
            reinterpret_cast<void const**>(&supportedFmts),
            &numFmts
        ) >= 0
        && supportedFmts != nullptr && numFmts > 0) {
        encCtx->sample_fmt = supportedFmts[0];
    } else {
        encCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    }

    if ((outCtx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        encCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    ASSERT_GE(avcodec_open2(encCtx.get(), encoder, nullptr), 0);
    ASSERT_GE(avcodec_parameters_from_context(stream->codecpar, encCtx.get()), 0);
    stream->time_base = encCtx->time_base;

    if ((outCtx->oformat->flags & AVFMT_NOFILE) == 0) {
        ASSERT_GE(avio_open(&outCtx->pb, utf8Path.c_str(), AVIO_FLAG_WRITE), 0);
    }
    ASSERT_GE(avformat_write_header(outCtx.get(), nullptr), 0);

    AVChannelLayout inLayout{};
    av_channel_layout_default(&inLayout, channels);
    SwrContext* rawSwr = nullptr;
    ASSERT_GE(
        swr_alloc_set_opts2(
            &rawSwr,
            &encCtx->ch_layout,
            encCtx->sample_fmt,
            sampleRate,
            &inLayout,
            AV_SAMPLE_FMT_FLT,
            sampleRate,
            0,
            nullptr
        ),
        0
    );
    av_channel_layout_uninit(&inLayout);
    media::SwrContextPtr swrCtx(rawSwr);
    ASSERT_NE(swrCtx, nullptr);
    ASSERT_GE(swr_init(swrCtx.get()), 0);

    int const          totalSamples = static_cast<int>(std::llround(durationSeconds * static_cast<double>(sampleRate)));
    std::vector<float> sineInterleaved(static_cast<size_t>(totalSamples) * static_cast<size_t>(channels));
    constexpr double   kFreqHz = 440.0;
    constexpr double   kAmp    = 0.5;
    for (int i = 0; i < totalSamples; ++i) {
        double const t      = static_cast<double>(i) / static_cast<double>(sampleRate);
        float const  sample = static_cast<float>(kAmp * std::sin(2.0 * std::numbers::pi * kFreqHz * t));
        for (int ch = 0; ch < channels; ++ch) {
            sineInterleaved[static_cast<size_t>(i) * static_cast<size_t>(channels) + static_cast<size_t>(ch)] = sample;
        }
    }

    media::AvAudioFifoPtr fifo(av_audio_fifo_alloc(encCtx->sample_fmt, channels, totalSamples + 4096));
    ASSERT_NE(fifo, nullptr);

    media::AvFramePtr convertedFrame(av_frame_alloc());
    ASSERT_NE(convertedFrame, nullptr);
    convertedFrame->nb_samples  = totalSamples;
    convertedFrame->format      = encCtx->sample_fmt;
    convertedFrame->sample_rate = sampleRate;
    ASSERT_GE(av_channel_layout_copy(&convertedFrame->ch_layout, &encCtx->ch_layout), 0);
    ASSERT_GE(av_frame_get_buffer(convertedFrame.get(), 0), 0);

    uint8_t const* inData[1] = {reinterpret_cast<uint8_t const*>(sineInterleaved.data())};
    int const converted = swr_convert(swrCtx.get(), convertedFrame->extended_data, totalSamples, inData, totalSamples);
    ASSERT_GE(converted, 0);
    ASSERT_EQ(av_audio_fifo_write(fifo.get(), reinterpret_cast<void**>(convertedFrame->data), converted), converted);

    media::AvPacketPtr pkt(av_packet_alloc());
    media::AvFramePtr  encFrame(av_frame_alloc());
    ASSERT_NE(pkt, nullptr);
    ASSERT_NE(encFrame, nullptr);

    auto drainEncoderPackets = [&]() {
        for (;;) {
            int const recvErr = avcodec_receive_packet(encCtx.get(), pkt.get());
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                break;
            }
            ASSERT_GE(recvErr, 0);
            av_packet_rescale_ts(pkt.get(), encCtx->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            ASSERT_GE(av_interleaved_write_frame(outCtx.get(), pkt.get()), 0);
            av_packet_unref(pkt.get());
        }
    };

    int const frameSize = (encCtx->frame_size > 0) ? encCtx->frame_size : 1024;
    int64_t   nextPts   = 0;
    while (av_audio_fifo_size(fifo.get()) > 0) {
        int const chunk       = std::min(av_audio_fifo_size(fifo.get()), frameSize);
        encFrame->nb_samples  = chunk;
        encFrame->format      = encCtx->sample_fmt;
        encFrame->sample_rate = sampleRate;
        ASSERT_GE(av_channel_layout_copy(&encFrame->ch_layout, &encCtx->ch_layout), 0);
        ASSERT_GE(av_frame_get_buffer(encFrame.get(), 0), 0);
        ASSERT_EQ(av_audio_fifo_read(fifo.get(), reinterpret_cast<void**>(encFrame->data), chunk), chunk);

        encFrame->pts  = nextPts;
        nextPts       += chunk;

        ASSERT_GE(avcodec_send_frame(encCtx.get(), encFrame.get()), 0);
        av_frame_unref(encFrame.get());
        drainEncoderPackets();
    }

    ASSERT_GE(avcodec_send_frame(encCtx.get(), nullptr), 0);
    drainEncoderPackets();
    ASSERT_GE(av_write_trailer(outCtx.get()), 0);
}

void verifyEncodedAndDecoded(
    std::filesystem::path const& filePath,
    AVCodecID                    codecId,
    int                          sampleRate,
    int                          channels,
    uint64_t                     minFrames,
    uint64_t                     maxFrames,
    char const*                  muxerName = nullptr
) {
    writeSineAudioFile(filePath, codecId, sampleRate, channels, 0.25, muxerName);

    std::vector<float> pcm;
    auto const         err = decodeAudioFileTo48kStereoFloat(filePath, pcm, MaxDecodedFrames);
    EXPECT_FALSE(err.has_value());
    EXPECT_EQ(pcm.size() % DecodedAudioAsset::Channels, 0u);

    uint64_t const frames = pcm.size() / DecodedAudioAsset::Channels;
    EXPECT_GE(frames, minFrames);
    EXPECT_LE(frames, maxFrames);
    EXPECT_GT(computeRms(pcm), 0.1);

    AvAudioFileDecoder                                            avDecoder;
    ports::ScopedPortRegistration<ports::IAudioFileDecoder> const decoderGuard(
        &avDecoder,
        &ports::tryAudioFileDecoder,
        &ports::setAudioFileDecoder
    );

    auto const asset = loadAudioFileSync(core::util::pathToUtf8(filePath));
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(asset->state, AudioLoadState::Ready);
    EXPECT_GE(asset->frameCount(), minFrames);
    EXPECT_LE(asset->frameCount(), maxFrames);
    EXPECT_GT(computeRms(asset->pcmInterleaved), 0.1);
}

TEST(ExternalAudioCacheTest, RepeatedShutdownClearsAssetsAndAllowsFreshDecodeAfterStartup) {
    ScopedTempDir const dir("audio_cache_restart");
    auto const          file = dir.path / "tone.mka";
    writeSineAudioFile(file, AV_CODEC_ID_FLAC, 44100, 1, 0.25, "matroska");
    auto const                                                    path = core::util::pathToUtf8(file);
    AvAudioFileDecoder                                            decoder;
    ports::ScopedPortRegistration<ports::IAudioFileDecoder> const guard(
        &decoder,
        &ports::tryAudioFileDecoder,
        &ports::setAudioFileDecoder
    );
    ExternalAudioCache cache;
    for (int cycle = 0; cycle < 2; ++cycle) {
        cache.startup();
        auto asset = cache.getOrRequest(path);
        ASSERT_TRUE(asset && asset->state == AudioLoadState::Pending);
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (asset->state == AudioLoadState::Pending && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            asset = cache.getOrRequest(path);
            ASSERT_NE(asset, nullptr);
        }
        ASSERT_EQ(asset->state, AudioLoadState::Ready);
        EXPECT_GT(asset->frameCount(), 0u);
        cache.shutdown();
        cache.shutdown();
        auto const rejected = cache.getOrRequest(path);
        ASSERT_TRUE(rejected && rejected->state == AudioLoadState::Failed);
        EXPECT_EQ(asset->state, AudioLoadState::Ready);
    }
}

TEST(ExternalAudioCacheTest, RejectsNonRegularInputBeforeDecode) {
    ScopedTempDir const dir("audio_non_regular");
    auto const          asset = loadAudioFileSync(core::util::pathToUtf8(dir.path));
    ASSERT_TRUE(asset && asset->state == AudioLoadState::Failed);
    EXPECT_NE(asset->errorMessage.find("regular file"), std::string::npos);
    EXPECT_TRUE(asset->pcmInterleaved.empty());
}

#if defined(__linux__)
TEST(ExternalAudioCacheTest, RejectsOversizedSparseFileBeforeDecode) {
    ScopedTempDir const dir("audio_oversize");
    auto const          file = dir.path / "large.wav";
    std::ofstream(file, std::ios::binary).close();
    // Extending an empty file on Linux leaves a hole instead of writing 512 MiB.
    std::filesystem::resize_file(file, 512ULL * 1024 * 1024 + 1);
    auto const asset = loadAudioFileSync(core::util::pathToUtf8(file));
    ASSERT_TRUE(asset && asset->state == AudioLoadState::Failed);
    EXPECT_NE(asset->errorMessage.find("512 MiB"), std::string::npos);
    EXPECT_TRUE(asset->pcmInterleaved.empty());
}
#endif

TEST(ExternalAudioPreviewTest, RepeatedShutdownClosesOnceAndStartupReopensDevice) {
    struct Output final : ports::IPcmAudioOutput {
        bool opened{};
        int  closes{};
        bool isOpen() const noexcept override { return opened; }
        bool open(ports::PcmAudioSpec const&) override {
            opened = true;
            return true;
        }
        void close() override {
            ++closes;
            opened = false;
        }
        void        reset() override {}
        void        reclaimCompleted() override {}
        std::size_t inFlightCount() const noexcept override { return 0; }
        std::size_t availableSlotCount() const noexcept override { return 0; }
        bool        submitBuffer(int16_t const*, std::size_t) override { return false; }
    } output;
    ports::ScopedPortRegistration<ports::IPcmAudioOutput> const guard(
        &output,
        &ports::tryPcmAudioOutput,
        &ports::setPcmAudioOutput
    );
    state::editing::model::EditorStateExt project;
    project.totalTicks = 200;
    auto& track        = project.audioTracks.emplace_back();
    track.enabled      = true;
    track.volume       = 1.0f;
    auto& clip         = track.clips.emplace_back();
    clip.filePath      = "preview.wav";
    clip.volume        = 1.0f;
    ExternalAudioPreview preview;
    auto const           update = [&] { preview.update(project, 0.0L, true, false, false, 1.0f, false); };
    for (int cycle = 1; cycle <= 2; ++cycle) {
        preview.startup();
        update();
        ASSERT_TRUE(output.isOpen());
        preview.shutdown();
        preview.shutdown();
        update();
        EXPECT_FALSE(output.isOpen());
        EXPECT_EQ(output.closes, cycle);
    }
}

TEST(AvAudioDecoderTest, DecodesFlac44100MonoTo48kStereo) {
    ScopedTempDir const dir("av_audio_flac");
    verifyEncodedAndDecoded(dir.path / "tone.mka", AV_CODEC_ID_FLAC, 44100, 1, 11000, 13000, "matroska");
}

TEST(AvAudioDecoderTest, DecodesM4aAac48kStereo) {
    ScopedTempDir const dir("av_audio_m4a");
    verifyEncodedAndDecoded(dir.path / "tone.m4a", AV_CODEC_ID_AAC, 48000, 2, 11000, 14500, "mp4");
}

TEST(AvAudioDecoderTest, DecodesWebmOpus48kStereo) {
    ScopedTempDir const dir("av_audio_webm");
    verifyEncodedAndDecoded(dir.path / "tone.webm", AV_CODEC_ID_OPUS, 48000, 2, 11000, 14500);
}

TEST(AvAudioDecoderTest, RejectsAudioExceedingMaxFramesCap) {
    ScopedTempDir const dir("av_audio_cap");
    auto const          flacPath = dir.path / "tone.mka";
    writeSineAudioFile(flacPath, AV_CODEC_ID_FLAC, 44100, 1, 0.25, "matroska");

    std::vector<float> pcm(16, 1.0f);
    auto const         err = decodeAudioFileTo48kStereoFloat(flacPath, pcm, 1000);
    EXPECT_TRUE(err.has_value());
    EXPECT_FALSE(err->empty());
    EXPECT_TRUE(pcm.empty());
}

TEST(AvAudioDecoderTest, RejectsMissingAndCorruptFiles) {
    ScopedTempDir const dir("av_audio_err");

    std::vector<float> pcm(8, 0.5f);
    auto const missingErr = decodeAudioFileTo48kStereoFloat(dir.path / "does_not_exist.flac", pcm, MaxDecodedFrames);
    EXPECT_TRUE(missingErr.has_value());
    EXPECT_FALSE(missingErr->empty());
    EXPECT_TRUE(pcm.empty());

    auto const corruptPath = dir.path / "corrupt.m4a";
    {
        std::ofstream out(corruptPath, std::ios::binary);
        char const    garbage[] = "not_a_valid_media_container_0123456789abcdef";
        out.write(garbage, sizeof(garbage));
    }

    pcm.assign(8, 0.5f);
    auto const corruptErr = decodeAudioFileTo48kStereoFloat(corruptPath, pcm, MaxDecodedFrames);
    EXPECT_TRUE(corruptErr.has_value());
    EXPECT_FALSE(corruptErr->empty());
    EXPECT_TRUE(pcm.empty());
}

} // namespace
} // namespace playback::audio::external

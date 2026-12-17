#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExportAudioWav.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/media/AvCustomIo.h"
#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

using audio::exportcap::WavWriter;
using audio::exportmux::muxAudioIntoVideo;
using media::AvCustomIo;
using testing::ScopedTempDir;
using testing::fakes::FakePlatformHost;
using testing::fakes::ScopedFakePlatformHost;

static_assert(!std::is_copy_constructible_v<AvCustomIo> && !std::is_move_constructible_v<AvCustomIo>);

AvCustomIo::File openTestFile(ScopedTempDir const& dir) {
    auto const path = (dir.path() / "output.bin").string();
    return {std::fopen(path.c_str(), "w+b"), &std::fclose};
}

TEST(AvCustomIoTest, FaststartReaderSharesBytesAndHasIndependentPosition) {
    ScopedTempDir const dir("av_custom_io_reader");
    AVFormatContext     fmt{};
    AvCustomIo          io;
    io.reserve(openTestFile(dir));
    ASSERT_TRUE(io.attach(&fmt));
    EXPECT_TRUE((fmt.flags & AVFMT_FLAG_CUSTOM_IO) != 0);
    auto*         writer = fmt.pb;
    uint8_t const data[]{1, 2, 3, 4};
    avio_write(writer, data, 4);
    avio_flush(writer);

    AVIOContext* reader{};
    EXPECT_EQ(fmt.io_open(&fmt, &reader, nullptr, AVIO_FLAG_READ_WRITE, nullptr), AVERROR(EINVAL));
    ASSERT_EQ(fmt.io_open(&fmt, &reader, nullptr, AVIO_FLAG_READ, nullptr), 0);
    EXPECT_TRUE(reader->write_packet == nullptr);
    EXPECT_EQ(reader->seek(reader->opaque, 0, AVSEEK_SIZE | AVSEEK_FORCE), 4);
    uint8_t buffer[8]{};
    EXPECT_EQ(reader->read_packet(reader->opaque, buffer, 8), 4);
    EXPECT_EQ(buffer[0], 1);
    EXPECT_EQ(buffer[3], 4);
    EXPECT_EQ(reader->read_packet(reader->opaque, buffer, 8), AVERROR_EOF);

    // Switch direction twice without moving the physical offset.
    EXPECT_EQ(reader->seek(reader->opaque, 0, SEEK_SET), 0);
    EXPECT_EQ(reader->read_packet(reader->opaque, buffer, 1), 1);
    EXPECT_EQ(writer->seek(writer->opaque, -3, SEEK_END), 1);
    EXPECT_EQ(writer->write_packet(writer->opaque, data + 3, 1), 1);
    EXPECT_EQ(reader->seek(reader->opaque, 1, SEEK_CUR), 2);
    EXPECT_EQ(reader->read_packet(reader->opaque, buffer, 1), 1);
    EXPECT_EQ(buffer[0], 3);
    EXPECT_EQ(writer->seek(writer->opaque, 0, AVSEEK_SIZE), 4);
    EXPECT_EQ(writer->seek(writer->opaque, 0, SEEK_CUR), 2);
    EXPECT_EQ(fmt.io_close2(&fmt, reader), 0);

    ASSERT_EQ(fmt.io_open(&fmt, &reader, nullptr, AVIO_FLAG_READ, nullptr), 0);
    EXPECT_EQ(reader->read_packet(reader->opaque, buffer, 2), 2);
    EXPECT_EQ(buffer[0], 1);
    EXPECT_EQ(buffer[1], 4);
    EXPECT_EQ(fmt.io_close2(&fmt, reader), 0);
    EXPECT_EQ(io.close(&fmt), 0);
    EXPECT_TRUE(fmt.pb == nullptr);
    EXPECT_EQ(io.close(&fmt), 0);
}

TEST(AvCustomIoTest, InvalidSeeksPreservePositionAndWriteOverflowIsSticky) {
    ScopedTempDir const dir("av_custom_io_seek");
    AVFormatContext     fmt{};
    AvCustomIo          io;
    ASSERT_TRUE(io.attach(&fmt, openTestFile(dir)));
    auto*      pb  = fmt.pb;
    auto const max = std::numeric_limits<int64_t>::max();
    EXPECT_EQ(pb->seek(pb->opaque, -1, SEEK_SET), AVERROR(EINVAL));
    EXPECT_EQ(pb->seek(pb->opaque, 0, 99), AVERROR(EINVAL));
    EXPECT_EQ(pb->seek(pb->opaque, max, SEEK_SET | AVSEEK_FORCE), max);
    EXPECT_EQ(pb->seek(pb->opaque, 1, SEEK_CUR), AVERROR(EINVAL));
    EXPECT_EQ(pb->seek(pb->opaque, 0, SEEK_CUR), max);
    uint8_t byte{};
    EXPECT_EQ(pb->write_packet(pb->opaque, &byte, 1), AVERROR(EIO));
    EXPECT_EQ(pb->seek(pb->opaque, 0, SEEK_SET), 0);
    EXPECT_EQ(pb->write_packet(pb->opaque, &byte, 1), AVERROR(EIO));
    pb->error = AVERROR(ENOSPC);
    EXPECT_EQ(io.close(&fmt), AVERROR(ENOSPC));
    EXPECT_TRUE(fmt.pb == nullptr);
    EXPECT_EQ(io.close(nullptr), AVERROR(EIO));
}

TEST(AvCustomIoTest, CloseBeforeAttachAndFailedOwnershipTransferAreSafe) {
    ScopedTempDir const dir("av_custom_io_close");
    AVFormatContext     fmt{};
    AvCustomIo          io;
    EXPECT_EQ(io.close(nullptr), 0);
    io.reserve(openTestFile(dir));
    ASSERT_TRUE(io.isOpen());
    EXPECT_FALSE(io.attach(nullptr));
    EXPECT_EQ(io.close(&fmt), 0);
    EXPECT_FALSE(io.isOpen());
    EXPECT_EQ(io.close(nullptr), 0);

    auto file = openTestFile(dir);
    EXPECT_FALSE(io.attach(nullptr, std::move(file)));
    ASSERT_TRUE(file != nullptr);
    ASSERT_TRUE(io.attach(&fmt, std::move(file)));
    EXPECT_TRUE(file == nullptr);
    EXPECT_EQ(io.close(nullptr), 0);
    EXPECT_TRUE(fmt.pb == nullptr);
}

struct ScopedVideoTestGuard {
    ScopedVideoTestGuard() {
        media::ensureAvLoggingConfigured();
        stopEncoderDetection();
    }

    ~ScopedVideoTestGuard() {
        waitForDetection();
        stopEncoderDetection();
    }

    void waitForDetection() const {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        while (!detectedEncoderCapabilities().has_value() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ScopedVideoTestGuard(ScopedVideoTestGuard const&)            = delete;
    ScopedVideoTestGuard& operator=(ScopedVideoTestGuard const&) = delete;
};

struct DemuxSummary {
    int       videoStreamCount{0};
    int       audioStreamCount{0};
    AVCodecID videoCodecId{AV_CODEC_ID_NONE};
    AVCodecID audioCodecId{AV_CODEC_ID_NONE};
    int       width{0};
    int       height{0};
    int       pixelFormat{AV_PIX_FMT_NONE};
    bool      hasVideoExtradata{false};
    int       videoPackets{0};
    int       audioPackets{0};
};

[[nodiscard]] DemuxSummary inspectMediaFile(std::filesystem::path const& path) {
    media::ensureAvLoggingConfigured();
    std::string const utf8 = core::util::pathToUtf8(path);

    AVFormatContext* rawCtx = nullptr;
    EXPECT_GE(avformat_open_input(&rawCtx, utf8.c_str(), nullptr, nullptr), 0);
    media::AvFormatInputPtr ctx(rawCtx);
    if (!ctx) {
        return {};
    }
    EXPECT_GE(avformat_find_stream_info(ctx.get(), nullptr), 0);

    DemuxSummary summary;
    int          videoIdx = -1;
    int          audioIdx = -1;
    for (unsigned i = 0; i < ctx->nb_streams; ++i) {
        AVStream const* stream = ctx->streams[i];
        if (stream == nullptr || stream->codecpar == nullptr) {
            continue;
        }
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++summary.videoStreamCount;
            if (videoIdx < 0) {
                videoIdx             = static_cast<int>(i);
                summary.videoCodecId = stream->codecpar->codec_id;
                summary.width        = stream->codecpar->width;
                summary.height       = stream->codecpar->height;
                summary.pixelFormat  = stream->codecpar->format;
                summary.hasVideoExtradata =
                    stream->codecpar->extradata != nullptr && stream->codecpar->extradata_size > 0;
            }
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++summary.audioStreamCount;
            if (audioIdx < 0) {
                audioIdx             = static_cast<int>(i);
                summary.audioCodecId = stream->codecpar->codec_id;
            }
        }
    }

    media::AvPacketPtr pkt(av_packet_alloc());
    if (pkt) {
        while (av_read_frame(ctx.get(), pkt.get()) >= 0) {
            if (pkt->stream_index == videoIdx) {
                ++summary.videoPackets;
            } else if (pkt->stream_index == audioIdx) {
                ++summary.audioPackets;
            }
            av_packet_unref(pkt.get());
        }
    }
    return summary;
}

[[nodiscard]] visuals::CapturedFrame
makePatternFrame(uint64_t frameIndex, uint32_t width, uint32_t height, bool withAlpha, bool alphaKeyed) {
    visuals::CapturedFrame frame;
    frame.ticket.frameIndex     = frameIndex;
    frame.ticket.ptsNumerator   = static_cast<int64_t>(frameIndex);
    frame.ticket.ptsDenominator = 60;
    frame.width                 = width;
    frame.height                = height;
    frame.rowPitch              = width * 4u;
    frame.pixelFormat           = visuals::FramePixelFormat::Rgba8;
    frame.colorSpace            = visuals::FrameColorSpace::SdrSrgb;
    frame.alphaKeyed            = alphaKeyed;
    frame.pixels.resize(static_cast<std::size_t>(width) * height * 4u);

    auto* dst = reinterpret_cast<uint8_t*>(frame.pixels.data());
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            std::size_t const idx         = (static_cast<std::size_t>(y) * width + x) * 4u;
            bool const        transparent = withAlpha && ((x + y) % 2u == 0u);
            dst[idx + 0]                  = static_cast<uint8_t>((x * 7u + frameIndex * 29u) & 0xFFu);
            dst[idx + 1]                  = static_cast<uint8_t>((y * 11u + frameIndex * 17u) & 0xFFu);
            dst[idx + 2]                  = static_cast<uint8_t>(((x + y) * 5u + frameIndex * 13u) & 0xFFu);
            dst[idx + 3]                  = transparent ? 0u : 255u;
        }
    }
    return frame;
}

[[nodiscard]] CompiledExportPlan makeVideoPlan(
    std::filesystem::path const& dir,
    std::string                  name,
    std::filesystem::path const& outputPath,
    ExportContainer              container,
    ExportVideoCodec             codec,
    uint32_t                     width,
    uint32_t                     height,
    uint64_t                     frameCount,
    bool                         transparentBackground = false
) {
    CompiledExportPlan plan;
    plan.settings.outputDirectory       = dir;
    plan.settings.outputName            = std::move(name);
    plan.settings.frameRate             = {60, 1};
    plan.settings.resolutionX           = width;
    plan.settings.resolutionY           = height;
    plan.settings.container             = container;
    plan.settings.videoCodec            = codec;
    plan.settings.encoder               = ExportEncoderBackend::Software;
    plan.settings.quality               = ExportQuality::Medium;
    plan.settings.encodeSpeed           = VideoEncodeSpeed::Fastest;
    plan.settings.transparentBackground = transparentBackground;
    plan.outputPath                     = outputPath;
    plan.frameCount                     = frameCount;
    return plan;
}

void encodeVideoFrames(
    CompiledExportPlan const& plan,
    uint32_t                  width,
    uint32_t                  height,
    uint64_t                  frameCount,
    bool                      withAlpha,
    bool                      alphaKeyed
) {
    ASSERT_TRUE(FfmpegVideoWriter::isAvailable());
    FfmpegVideoWriter writer(2u);
    ASSERT_TRUE(writer.open(plan));

    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (uint64_t i = 0; i < frameCount; ++i) {
        auto frame = makePatternFrame(i, width, height, withAlpha, alphaKeyed);
        for (;;) {
            auto const res = writer.trySubmit(frame);
            if (res == FrameWriterSubmitResult::Accepted) {
                break;
            }
            ASSERT_EQ(res, FrameWriterSubmitResult::Backpressured);
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    ASSERT_TRUE(writer.requestFinish());
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Completed) << done.message;
    EXPECT_EQ(done.error, ExportError::None) << done.message;
    EXPECT_EQ(done.submittedFrames, frameCount);
    EXPECT_EQ(done.writtenFrames, frameCount);
    EXPECT_TRUE(std::filesystem::is_regular_file(plan.outputPath));
}

void writeStereoToneWav(std::filesystem::path const& wavPath, std::size_t frameCount) {
    WavWriter wav;
    ASSERT_TRUE(wav.open(wavPath, 2u));
    std::vector<float> samples(frameCount * 2u);
    for (std::size_t i = 0; i < frameCount; ++i) {
        double const phase   = 2.0 * std::numbers::pi * 440.0 * static_cast<double>(i) / 48000.0;
        float const  val     = static_cast<float>(0.25 * std::sin(phase));
        samples[i * 2u]      = val;
        samples[i * 2u + 1u] = -val;
    }
    wav.append(samples.data(), samples.size());
    wav.finalize();
    ASSERT_TRUE(std::filesystem::is_regular_file(wavPath));
}

void writeBytes(std::filesystem::path const& path, std::string_view content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

[[nodiscard]] std::string readBytes(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return {};
    }
    auto const size = in.tellg();
    if (size <= 0) {
        return {};
    }
    std::string content(static_cast<std::size_t>(size), '\0');
    in.seekg(0, std::ios::beg);
    in.read(content.data(), size);
    return content;
}

TEST(AvVideoMuxTest, EncodesMp4H264AndDemuxesStream) {
    ScopedTempDir const    tempDir("av_video_mp4_h264");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedVideoTestGuard   guard;

    auto const outputPath = tempDir.child("clip.mp4");
    auto const plan =
        makeVideoPlan(tempDir.path(), "clip", outputPath, ExportContainer::Mp4, ExportVideoCodec::H264, 64u, 64u, 6u);
    encodeVideoFrames(plan, 64u, 64u, 6u, false, false);

    auto const summary = inspectMediaFile(outputPath);
    EXPECT_EQ(summary.videoStreamCount, 1);
    EXPECT_EQ(summary.audioStreamCount, 0);
    EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_H264);
    EXPECT_EQ(summary.width, 64);
    EXPECT_EQ(summary.height, 64);
    EXPECT_GE(summary.videoPackets, 6);
}

TEST(AvVideoMuxTest, MediaCodecH264PreservesDisplayDimensionsAndDrainsMp4AndMkv) {
    ScopedTempDir const    tempDir("av_video_mediacodec");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedVideoTestGuard   guard;
    guard.waitForDetection();
    if (!encoderCapabilitiesOrSoftware().has("h264_mediacodec")) {
        SKIP_TEST();
    }

    constexpr int frameCount = 16;
    auto const check = [&](char const* name, ExportContainer container, uint32_t width, uint32_t height) {
        auto const outputPath = tempDir.child(name);
        auto plan = makeVideoPlan(
            tempDir.path(), name, outputPath, container, ExportVideoCodec::H264, width, height, frameCount
        );
        plan.settings.encoder = ExportEncoderBackend::MediaCodec;
        encodeVideoFrames(plan, width, height, frameCount, false, false);

        auto const summary = inspectMediaFile(outputPath);
        EXPECT_EQ(summary.videoStreamCount, 1);
        EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_H264);
        EXPECT_TRUE(summary.hasVideoExtradata);
        EXPECT_NE(summary.pixelFormat, AV_PIX_FMT_NONE);
        EXPECT_EQ(summary.width, static_cast<int>(width));
        EXPECT_EQ(summary.height, static_cast<int>(height));
        EXPECT_GE(summary.videoPackets, frameCount);
    };
    check("small.mp4", ExportContainer::Mp4, 320u, 180u);
    check("small.mkv", ExportContainer::Mkv, 320u, 180u);
    check("full.mp4", ExportContainer::Mp4, 1920u, 1080u);
    check("full.mkv", ExportContainer::Mkv, 1920u, 1080u);
}

TEST(AvVideoMuxTest, PadsOddDimensionsToEvenForH264Mp4) {
    ScopedTempDir const    tempDir("av_video_mp4_odd");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedVideoTestGuard   guard;

    auto const outputPath = tempDir.child("odd.mp4");
    auto const plan =
        makeVideoPlan(tempDir.path(), "odd", outputPath, ExportContainer::Mp4, ExportVideoCodec::H264, 65u, 65u, 4u);
    encodeVideoFrames(plan, 65u, 65u, 4u, false, false);

    auto const summary = inspectMediaFile(outputPath);
    EXPECT_EQ(summary.videoStreamCount, 1);
    EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_H264);
    EXPECT_EQ(summary.width, 66);
    EXPECT_EQ(summary.height, 66);
    EXPECT_GE(summary.videoPackets, 4);
}

TEST(AvVideoMuxTest, EncodesWebmVp9MovProResAlphaAndGifOpaqueAndAlpha) {
    ScopedTempDir const    tempDir("av_video_codecs");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedVideoTestGuard   guard;

    {
        auto const out = tempDir.child("clip.webm");
        auto const plan =
            makeVideoPlan(tempDir.path(), "clip_vp9", out, ExportContainer::WebM, ExportVideoCodec::Vp9, 64u, 64u, 4u);
        encodeVideoFrames(plan, 64u, 64u, 4u, false, false);
        auto const summary = inspectMediaFile(out);
        EXPECT_EQ(summary.videoStreamCount, 1);
        EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_VP9);
        EXPECT_EQ(summary.width, 64);
        EXPECT_EQ(summary.height, 64);
        EXPECT_GE(summary.videoPackets, 4);
    }

    {
        auto const out  = tempDir.child("alpha.mov");
        auto const plan = makeVideoPlan(
            tempDir.path(),
            "alpha_mov",
            out,
            ExportContainer::Mov,
            ExportVideoCodec::ProRes,
            64u,
            64u,
            4u,
            true
        );
        encodeVideoFrames(plan, 64u, 64u, 4u, true, true);
        auto const summary = inspectMediaFile(out);
        EXPECT_EQ(summary.videoStreamCount, 1);
        EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_PRORES);
        EXPECT_EQ(summary.width, 64);
        EXPECT_EQ(summary.height, 64);
        EXPECT_GE(summary.videoPackets, 4);
    }

    {
        auto const out = tempDir.child("opaque.gif");
        auto const plan =
            makeVideoPlan(tempDir.path(), "opaque_gif", out, ExportContainer::Gif, ExportVideoCodec::Gif, 64u, 64u, 4u);
        encodeVideoFrames(plan, 64u, 64u, 4u, false, false);
        auto const summary = inspectMediaFile(out);
        EXPECT_EQ(summary.videoStreamCount, 1);
        EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_GIF);
        EXPECT_EQ(summary.width, 64);
        EXPECT_EQ(summary.height, 64);
        EXPECT_GE(summary.videoPackets, 1);
    }

    {
        auto const out = tempDir.child("alpha.gif");
        auto const plan =
            makeVideoPlan(tempDir.path(), "alpha_gif", out, ExportContainer::Gif, ExportVideoCodec::Gif, 64u, 64u, 4u);
        encodeVideoFrames(plan, 64u, 64u, 4u, true, true);
        auto const summary = inspectMediaFile(out);
        EXPECT_EQ(summary.videoStreamCount, 1);
        EXPECT_EQ(summary.videoCodecId, AV_CODEC_ID_GIF);
        EXPECT_EQ(summary.width, 64);
        EXPECT_EQ(summary.height, 64);
        EXPECT_GE(summary.videoPackets, 1);
    }
}

TEST(AvVideoMuxTest, ZeroFrameFinishCancelsWithoutLeavingFiles) {
    ScopedTempDir const    tempDir("av_video_zero_frames");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedVideoTestGuard   guard;

    auto const outputPath = tempDir.child("empty.mp4");
    auto const tempPath   = tempDir.child("empty.part.mp4");
    auto const plan =
        makeVideoPlan(tempDir.path(), "empty", outputPath, ExportContainer::Mp4, ExportVideoCodec::H264, 64u, 64u, 0u);

    FfmpegVideoWriter writer(2u);
    ASSERT_TRUE(writer.open(plan));
    ASSERT_TRUE(writer.requestFinish());
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Cancelled);
    EXPECT_EQ(done.writtenFrames, 0u);
    EXPECT_FALSE(std::filesystem::exists(outputPath));
    EXPECT_FALSE(std::filesystem::exists(tempPath));
}

TEST(AvVideoMuxTest, MuxesAudioIntoMp4WebmAndMkvAndPreservesOnCorruptInput) {
    ScopedTempDir const    tempDir("av_audio_mux");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedVideoTestGuard   guard;

    struct MuxCase {
        char const*      videoName;
        char const*      muxTempName;
        char const*      wavName;
        ExportContainer  container;
        ExportVideoCodec videoCodec;
        AudioCodec       audioCodec;
        uint32_t         bitrateKbps;
        AVCodecID        expectedVideo;
        AVCodecID        expectedAudio;
    };

    MuxCase const cases[] = {
        {"clip.mp4",
         "clip.mux.mp4",  "clip.wav",
         ExportContainer::Mp4,
         ExportVideoCodec::H264,
         AudioCodec::Aac,
         192u, AV_CODEC_ID_H264,
         AV_CODEC_ID_AAC },
        {"clip.webm",
         "clip.mux.webm", "clip_webm.wav",
         ExportContainer::WebM,
         ExportVideoCodec::Vp9,
         AudioCodec::Opus,
         128u, AV_CODEC_ID_VP9,
         AV_CODEC_ID_OPUS},
        {"clip.mkv",
         "clip.mux.mkv",  "clip_mkv.wav",
         ExportContainer::Mkv,
         ExportVideoCodec::H264,
         AudioCodec::Flac,
         0u,   AV_CODEC_ID_H264,
         AV_CODEC_ID_FLAC},
    };

    for (auto const& tc : cases) {
        auto const videoPath   = tempDir.child(tc.videoName);
        auto const muxTempPath = tempDir.child(tc.muxTempName);
        auto const wavPath     = tempDir.child(tc.wavName);

        auto const plan =
            makeVideoPlan(tempDir.path(), "mux_test", videoPath, tc.container, tc.videoCodec, 64u, 64u, 6u);
        encodeVideoFrames(plan, 64u, 64u, 6u, false, false);
        writeStereoToneWav(wavPath, 9600u);
        auto const originalWav = readBytes(wavPath);
        writeBytes(muxTempPath, "another-job");

        ASSERT_TRUE(muxAudioIntoVideo(videoPath, wavPath, tc.container, tc.audioCodec, tc.bitrateKbps));
        EXPECT_TRUE(std::filesystem::is_regular_file(videoPath));
        EXPECT_EQ(readBytes(wavPath), originalWav);
        EXPECT_EQ(readBytes(muxTempPath), "another-job");

        auto const summary = inspectMediaFile(videoPath);
        EXPECT_EQ(summary.videoStreamCount, 1);
        EXPECT_EQ(summary.audioStreamCount, 1);
        EXPECT_EQ(summary.videoCodecId, tc.expectedVideo);
        EXPECT_EQ(summary.audioCodecId, tc.expectedAudio);
        EXPECT_GT(summary.videoPackets, 0);
        EXPECT_GT(summary.audioPackets, 0);
    }

    auto const badVideo   = tempDir.child("corrupt.mp4");
    auto const badMuxTemp = tempDir.child("corrupt.mux.mp4");
    auto const keptWav    = tempDir.child("kept.wav");
    writeBytes(badVideo, "corrupt-video-bytes");
    writeBytes(badMuxTemp, "another-job");
    writeStereoToneWav(keptWav, 4800u);

    EXPECT_FALSE(muxAudioIntoVideo(badVideo, keptWav, ExportContainer::Mp4, AudioCodec::Aac, 192u));
    EXPECT_TRUE(std::filesystem::is_regular_file(badVideo));
    EXPECT_TRUE(std::filesystem::is_regular_file(keptWav));
    EXPECT_EQ(readBytes(badMuxTemp), "another-job");
    EXPECT_EQ(readBytes(badVideo), "corrupt-video-bytes");
}

} // namespace
} // namespace playback::exporting

#include "playback/audio/AvAudioDecoder.h"
#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExportAudioWav.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EcoModeJournal.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"
#include "playback/ports/AudioFileDecoder.h"
#include "playback/ports/PcmAudioOutput.h"
#include "playback/ports/ScopedPortRegistration.h"

extern "C" {
#include <libavutil/channel_layout.h>
}
#include "playback/ports/ProcessIdentity.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/state/editing/models/Track.h"
#include "playback/visuals/FrameCaptureTypes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback {
namespace {

using audio::exportcap::WavWriter;
using audio::exportmux::muxAudioIntoVideo;
using audio::external::AudioLoadState;
using audio::external::DecodedAudioAsset;
using audio::external::getOrRequestAudioAsset;
using audio::external::loadAudioFileSync;
using audio::external::mixExternalAudioForExport;
using audio::external::shutdownAudioCache;
using audio::external::shutdownPreview;
using audio::external::startupAudioCache;
using audio::external::startupPreview;
using audio::external::stopPreview;
using audio::external::updatePreview;
using exporting::AudioCodec;
using exporting::clearEcoModeJournal;
using exporting::CompiledExportPlan;
using exporting::CompiledExportSegment;
using exporting::detectedEncoderCapabilities;
using exporting::discardEcoModeJournals;
using exporting::EncoderCapabilities;
using exporting::ExportContainer;
using exporting::ExportEncoderBackend;
using exporting::ExportError;
using exporting::ExportVideoCodec;
using exporting::FfmpegVideoWriter;
using exporting::findInterruptedEcoModeJournals;
using exporting::FrameWriterState;
using exporting::FrameWriterSubmitResult;
using exporting::startEncoderDetection;
using exporting::stopEncoderDetection;
using exporting::writeEcoModeJournal;
using state::editing::model::AudioClip;
using state::editing::model::AudioTrack;
using state::editing::model::EditorStateExt;
using testing::ScopedTempDir;
using testing::fakes::FakePlatformHost;
using testing::fakes::ScopedFakePlatformHost;

class ScopedProcessIdentityGuard {
public:
    explicit ScopedProcessIdentityGuard(ports::IProcessIdentity* identity) noexcept
    : mPrevious(ports::tryProcessIdentity()) {
        ports::setProcessIdentity(identity);
    }

    ~ScopedProcessIdentityGuard() { ports::setProcessIdentity(mPrevious); }

    ScopedProcessIdentityGuard(ScopedProcessIdentityGuard const&)            = delete;
    ScopedProcessIdentityGuard& operator=(ScopedProcessIdentityGuard const&) = delete;

private:
    ports::IProcessIdentity* mPrevious{nullptr};
};

class ScopedCoreTeardown {
public:
    ScopedCoreTeardown() {
        stopEncoderDetection();
        startupAudioCache();
        startupPreview();
    }

    ~ScopedCoreTeardown() {
        stopEncoderDetection();
        shutdownPreview();
        shutdownAudioCache();
        startupAudioCache();
        startupPreview();
    }

    ScopedCoreTeardown(ScopedCoreTeardown const&)            = delete;
    ScopedCoreTeardown& operator=(ScopedCoreTeardown const&) = delete;
};

class FakeProcessIdentity final : public ports::IProcessIdentity {
public:
    [[nodiscard]] std::optional<ports::ProcessStamp> currentProcess() const override { return currentStamp; }

    [[nodiscard]] bool isProcessRunning(uint64_t pid, uint64_t createdAt) const override {
        return runningProcesses.contains({pid, createdAt});
    }

    std::optional<ports::ProcessStamp>      currentStamp;
    std::set<std::pair<uint64_t, uint64_t>> runningProcesses;
};

void writeTextFile(std::filesystem::path const& path, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

[[nodiscard]] std::string readTextFile(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return {};
    auto const size = in.tellg();
    if (size <= 0) return {};
    std::string content(static_cast<std::size_t>(size), '\0');
    in.seekg(0, std::ios::beg);
    in.read(content.data(), size);
    return content;
}

[[nodiscard]] std::optional<EncoderCapabilities> waitForEncoderCapabilities(std::chrono::milliseconds timeout) {
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto caps = detectedEncoderCapabilities(); caps.has_value()) {
            return caps;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return detectedEncoderCapabilities();
}

[[nodiscard]] visuals::CapturedFrame makeRgbaFrame(uint64_t frameIndex, uint32_t width, uint32_t height, uint8_t tag) {
    visuals::CapturedFrame frame;
    frame.ticket.frameIndex     = frameIndex;
    frame.ticket.ptsNumerator   = static_cast<int64_t>(frameIndex);
    frame.ticket.ptsDenominator = 60;
    frame.width                 = width;
    frame.height                = height;
    frame.rowPitch              = width * 4u;
    frame.pixelFormat           = visuals::FramePixelFormat::Rgba8;
    frame.colorSpace            = visuals::FrameColorSpace::SdrSrgb;
    frame.pixels.assign(static_cast<std::size_t>(width) * height * 4u, std::byte{tag});
    return frame;
}

struct DemuxCheckSummary {
    int       videoStreams{0};
    int       audioStreams{0};
    AVCodecID videoCodec{AV_CODEC_ID_NONE};
    AVCodecID audioCodec{AV_CODEC_ID_NONE};
    int       width{0};
    int       height{0};
    int       videoPackets{0};
    int       audioPackets{0};
};

[[nodiscard]] DemuxCheckSummary inspectDemuxFile(std::filesystem::path const& path) {
    media::ensureAvLoggingConfigured();
    std::string const utf8 = core::util::pathToUtf8(path);

    AVFormatContext* rawCtx = nullptr;
    EXPECT_GE(avformat_open_input(&rawCtx, utf8.c_str(), nullptr, nullptr), 0);
    media::AvFormatInputPtr ctx(rawCtx);
    if (!ctx) {
        return {};
    }
    EXPECT_GE(avformat_find_stream_info(ctx.get(), nullptr), 0);

    DemuxCheckSummary summary;
    int               videoIdx = -1;
    int               audioIdx = -1;
    for (unsigned i = 0; i < ctx->nb_streams; ++i) {
        AVStream const* stream = ctx->streams[i];
        if (stream == nullptr || stream->codecpar == nullptr) {
            continue;
        }
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++summary.videoStreams;
            if (videoIdx < 0) {
                videoIdx           = static_cast<int>(i);
                summary.videoCodec = stream->codecpar->codec_id;
                summary.width      = stream->codecpar->width;
                summary.height     = stream->codecpar->height;
            }
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++summary.audioStreams;
            if (audioIdx < 0) {
                audioIdx           = static_cast<int>(i);
                summary.audioCodec = stream->codecpar->codec_id;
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

CompiledExportPlan makeSilentMp4Plan(
    std::filesystem::path const& outputDir,
    std::filesystem::path const& outputPath,
    uint32_t                     width,
    uint32_t                     height,
    uint64_t                     frameCount
) {
    CompiledExportPlan plan;
    plan.settings.outputDirectory       = outputDir;
    plan.settings.outputName            = core::util::pathToUtf8(outputPath.stem());
    plan.settings.frameRate             = {60, 1};
    plan.settings.resolutionX           = width;
    plan.settings.resolutionY           = height;
    plan.settings.container             = ExportContainer::Mp4;
    plan.settings.videoCodec            = ExportVideoCodec::H264;
    plan.settings.encoder               = ExportEncoderBackend::Software;
    plan.settings.encodeSpeed           = exporting::VideoEncodeSpeed::Fastest;
    plan.settings.transparentBackground = false;
    plan.outputPath                     = outputPath;
    plan.frameCount                     = frameCount;
    return plan;
}

void writeSilentMp4Frames(
    std::filesystem::path const& outputDir,
    std::filesystem::path const& outputPath,
    uint32_t                     width,
    uint32_t                     height,
    uint64_t                     frameCount
) {
    ASSERT_TRUE(FfmpegVideoWriter::isAvailable());
    auto const        plan = makeSilentMp4Plan(outputDir, outputPath, width, height, frameCount);
    FfmpegVideoWriter writer(2u);
    ASSERT_TRUE(writer.open(plan));

    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (uint64_t i = 0; i < frameCount; ++i) {
        auto frame = makeRgbaFrame(i, width, height, static_cast<uint8_t>(0x11u + i * 0x11u));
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
    EXPECT_EQ(done.state, FrameWriterState::Completed);
    EXPECT_EQ(done.error, ExportError::None);
    EXPECT_EQ(done.submittedFrames, frameCount);
    EXPECT_EQ(done.writtenFrames, frameCount);
    EXPECT_TRUE(std::filesystem::is_regular_file(outputPath));
}

TEST(ExportNamingTest, GifExternalOnlyPreflightReservesWavAtVideoStem) {
    testing::ScopedTempDir const dir("gif_sidecar");
    exporting::ExportSettings    settings;
    settings.outputDirectory = dir.path();
    settings.outputName      = "scene.v2";
    settings.container       = ExportContainer::Gif;
    settings.videoCodec      = ExportVideoCodec::Gif;
    settings.audio           = false;
    settings.externalAudio   = true;
    auto const preflight     = [&] {
        return exporting::uniqueOutputName(settings.outputDirectory, settings.outputName, settings.container);
    };
    auto const video = exporting::buildExportOutputPath(settings);
    ASSERT_EQ(video, dir.path() / "scene.v2.gif");
    std::ofstream(dir.path() / "scene.v2.gif.wav") << "unrelated";
    EXPECT_EQ(preflight(), "scene.v2");
    std::ofstream(dir.path() / "scene.v2.wav") << "existing mix";
    EXPECT_EQ(preflight(), "scene.v2 (2)");
}

TEST(ProcessExportCoreTest, EcoModeJournalDetectsOnlyDeadSameHostMarkers) {
    ScopedTempDir const    tempDir("eco_mode_journal");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    FakeProcessIdentity    identity;
    auto const             sameHost  = tempDir.child("host_a/game.exe");
    auto const             otherHost = tempDir.child("host_b/game.exe");
    identity.currentStamp            = ports::ProcessStamp{1000u, 5000u, sameHost};
    identity.runningProcesses        = {
        {1000u, 5000u},
        {1002u, 5002u}
    };
    ScopedProcessIdentityGuard identityGuard(&identity);
    ScopedCoreTeardown         teardown;

    ASSERT_TRUE(writeEcoModeJournal());

    auto const sharedTemp   = host.dataDir() / "temp";
    auto const ownMarker    = sharedTemp / "eco-mode-restore-1000.marker";
    auto const deadSame     = sharedTemp / "eco-mode-restore-1001.marker";
    auto const liveSame     = sharedTemp / "eco-mode-restore-1002.marker";
    auto const deadOther    = sharedTemp / "eco-mode-restore-1003.marker";
    auto const malformed    = sharedTemp / "eco-mode-restore-malformed.marker";
    auto const sameHostUtf8 = core::util::pathToUtf8(sameHost);

    EXPECT_TRUE(std::filesystem::is_regular_file(ownMarker));
    writeTextFile(deadSame, "1001 5001\n" + sameHostUtf8 + "\n");
    writeTextFile(liveSame, "1002 5002\n" + sameHostUtf8 + "\n");
    writeTextFile(deadOther, "1003 5003\n" + core::util::pathToUtf8(otherHost) + "\n");
    writeTextFile(malformed, "corrupt-marker-without-pid\n");

    auto const interrupted = findInterruptedEcoModeJournals();
    ASSERT_EQ(interrupted.size(), std::size_t{1});
    EXPECT_EQ(interrupted.front(), deadSame);
    EXPECT_FALSE(std::filesystem::exists(malformed));
    EXPECT_TRUE(std::filesystem::exists(liveSame));
    EXPECT_TRUE(std::filesystem::exists(deadOther));
    EXPECT_TRUE(std::filesystem::exists(ownMarker));

    discardEcoModeJournals(interrupted);
    EXPECT_FALSE(std::filesystem::exists(deadSame));
    EXPECT_TRUE(std::filesystem::exists(liveSame));
    EXPECT_TRUE(std::filesystem::exists(deadOther));

    clearEcoModeJournal();
    EXPECT_FALSE(std::filesystem::exists(ownMarker));
}

TEST(ProcessExportCoreTest, SavingPresetsPreservesExistingTemporarySibling) {
    ScopedTempDir const temp("preset_temp_collision");
    auto const          file    = temp.child("export-presets.json");
    auto const          sibling = temp.child("export-presets.json.tmp");
    writeTextFile(sibling, "unrelated work");
    exporting::ExportPresetStore store(file);
    exporting::ExportPreset      preset;
    preset.name   = "Draft";
    auto const id = store.add(preset).id;
    ASSERT_TRUE(store.save());
    EXPECT_EQ(readTextFile(sibling), "unrelated work");
    exporting::ExportPresetStore reloaded(file);
    ASSERT_TRUE(reloaded.load());
    EXPECT_TRUE(reloaded.find(id) != nullptr);
}

TEST(ProcessExportCoreTest, PublishNewOutputPreservesExistingAndReplacedDestination) {
    ScopedTempDir const temp("publish_new_output");
    auto const          source = temp.child("staged.mp4");
    auto const          output = temp.child("clip.mp4");
    writeTextFile(source, "new export");
    writeTextFile(output, "original");

    std::error_code ec;
    EXPECT_FALSE(audio::exportmux::publishNewOutput(source, output, ec));
    EXPECT_TRUE(ec == std::errc::file_exists);
    EXPECT_EQ(readTextFile(output), "original");
    EXPECT_EQ(readTextFile(source), "new export");

    auto const replacement = temp.child("replacement.mp4");
    writeTextFile(replacement, "external replacement");
    std::filesystem::rename(replacement, output);
    ec.clear();
    EXPECT_FALSE(audio::exportmux::publishNewOutput(source, output, ec));
    EXPECT_TRUE(ec == std::errc::file_exists);
    EXPECT_EQ(readTextFile(output), "external replacement");
    EXPECT_EQ(readTextFile(source), "new export");
}

TEST(ProcessExportCoreTest, ExportAudioMuxerInvokesRunnerAndReplacesVideo) {
    ScopedTempDir const    tempDir("export_audio_muxer");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedCoreTeardown     teardown;

    auto const directoryEntries = [&] {
        std::set<std::filesystem::path> entries;
        for (auto const& entry : std::filesystem::directory_iterator(tempDir.path())) {
            entries.insert(entry.path());
        }
        return entries;
    };
    auto const corruptVideo = tempDir.child("corrupt.mp4");
    auto const corruptWav   = tempDir.child("corrupt.wav");
    writeTextFile(corruptVideo, "silent-video-content");
    writeTextFile(corruptWav, "sidecar-wav-content");
    auto const beforeFailure = directoryEntries();

    EXPECT_FALSE(muxAudioIntoVideo(corruptVideo, corruptWav, ExportContainer::Mp4, AudioCodec::Aac, 192u));
    EXPECT_EQ(readTextFile(corruptVideo), "silent-video-content");
    EXPECT_TRUE(std::filesystem::is_regular_file(corruptWav));
    EXPECT_EQ(readTextFile(corruptWav), "sidecar-wav-content");
    EXPECT_EQ(directoryEntries(), beforeFailure);

    auto const videoPath  = tempDir.child("clip.mp4");
    auto const sidecarWav = tempDir.child("clip.wav");
    writeSilentMp4Frames(tempDir.path(), videoPath, 64u, 64u, 4u);

    {
        WavWriter wav;
        ASSERT_TRUE(wav.open(sidecarWav, 2u));
        std::vector<float> samples(4800u * 2u, 0.25f);
        wav.append(samples.data(), samples.size());
        wav.finalize();
    }

    auto const beforeSuccess = directoryEntries();
    ASSERT_TRUE(muxAudioIntoVideo(videoPath, sidecarWav, ExportContainer::Mp4, AudioCodec::Aac, 192u));
    EXPECT_TRUE(std::filesystem::is_regular_file(videoPath));
    EXPECT_TRUE(std::filesystem::is_regular_file(sidecarWav));
    EXPECT_EQ(directoryEntries(), beforeSuccess);

    auto const summary = inspectDemuxFile(videoPath);
    EXPECT_EQ(summary.videoStreams, 1);
    EXPECT_EQ(summary.audioStreams, 1);
    EXPECT_EQ(summary.videoCodec, AV_CODEC_ID_H264);
    EXPECT_EQ(summary.audioCodec, AV_CODEC_ID_AAC);
    EXPECT_EQ(summary.width, 64);
    EXPECT_EQ(summary.height, 64);
    EXPECT_GE(summary.videoPackets, 4);
    EXPECT_GT(summary.audioPackets, 0);

    (void)waitForEncoderCapabilities(std::chrono::milliseconds(2000));
}

TEST(ProcessExportCoreTest, EncoderDetectionParsesListingAndProbesHardware) {
    ScopedTempDir const    tempDir("encoder_detection");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedCoreTeardown     teardown;

    startEncoderDetection();
    auto const caps = waitForEncoderCapabilities(std::chrono::milliseconds(5000));
    ASSERT_TRUE(caps.has_value());
    EXPECT_TRUE(caps->has("libx264"));
    EXPECT_TRUE(caps->has("libvpx-vp9"));
    EXPECT_TRUE(caps->has("prores_ks"));
    EXPECT_TRUE(caps->has("gif"));
    EXPECT_TRUE(caps->has("png"));
    EXPECT_FALSE(caps->has("nonexistent_encoder_xyz"));

    stopEncoderDetection();
    auto const fallbackCaps = exporting::encoderCapabilitiesOrSoftware();
    EXPECT_TRUE(fallbackCaps.has("libx264"));
    EXPECT_TRUE(fallbackCaps.has("libvpx-vp9"));
    EXPECT_TRUE(fallbackCaps.has("prores_ks"));
    EXPECT_TRUE(fallbackCaps.has("gif"));
    EXPECT_TRUE(fallbackCaps.has("png"));
    EXPECT_FALSE(fallbackCaps.has("nonexistent_encoder_xyz"));
}

TEST(ProcessExportCoreTest, FfmpegVideoWriterPipesRgbaAndCommitsOutput) {
    ScopedTempDir const    tempDir("ffmpeg_video_writer");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedCoreTeardown     teardown;

    constexpr uint32_t width      = 64u;
    constexpr uint32_t height     = 64u;
    constexpr uint64_t frameCount = 4u;
    auto const         outputDir  = tempDir.child("video");
    auto const         outputPath = outputDir / "export.mp4";
    auto const         legacyPart = outputDir / "export.part.mp4";
    writeTextFile(legacyPart, "unrelated");

    writeSilentMp4Frames(outputDir, outputPath, width, height, frameCount);
    EXPECT_EQ(readTextFile(legacyPart), "unrelated");
    for (auto const& entry : std::filesystem::directory_iterator(outputDir)) {
        EXPECT_TRUE(entry.path() == outputPath || entry.path() == legacyPart);
    }

    auto const summary = inspectDemuxFile(outputPath);
    EXPECT_EQ(summary.videoStreams, 1);
    EXPECT_EQ(summary.audioStreams, 0);
    EXPECT_EQ(summary.videoCodec, AV_CODEC_ID_H264);
    EXPECT_EQ(summary.width, 64);
    EXPECT_EQ(summary.height, 64);
    EXPECT_GE(summary.videoPackets, 4);

    // Wait for the background encoder detection triggered by open() to finish before destroying the test host.
    (void)waitForEncoderCapabilities(std::chrono::milliseconds(2000));
}

TEST(ProcessExportCoreTest, FfmpegVideoWriterPreservesLateOutputOnCancelAndPublishFailure) {
    ScopedTempDir const    tempDir("ffmpeg_late_output");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedCoreTeardown     teardown;
    for (bool cancel : {true, false}) {
        auto const dir    = tempDir.child(cancel ? "cancel" : "finish");
        auto const output = dir / "export.mp4";
        ASSERT_TRUE(std::filesystem::create_directory(dir));
        FfmpegVideoWriter writer(2u);
        ASSERT_TRUE(writer.open(makeSilentMp4Plan(dir, output, 64, 64, 1)));
        ASSERT_FALSE(std::filesystem::exists(output));
        writeTextFile(output, "unrelated");
        ASSERT_EQ(readTextFile(output), "unrelated");
        auto frame = makeRgbaFrame(0, 64, 64, 0x11);
        ASSERT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
        if (cancel) {
            writer.requestCancel();
        } else {
            ASSERT_TRUE(writer.requestFinish());
        }
        writer.wait();
        auto const done = writer.status();
        EXPECT_EQ(done.state, cancel ? FrameWriterState::Cancelled : FrameWriterState::Faulted);
        EXPECT_EQ(done.error, cancel ? ExportError::None : ExportError::OutputExists);
        EXPECT_EQ(readTextFile(output), "unrelated");
        for (auto const& entry : std::filesystem::directory_iterator(dir)) {
            EXPECT_EQ(entry.path(), output);
        }
    }
    (void)waitForEncoderCapabilities(std::chrono::milliseconds(2000));
}

void writeConstantFlacMka(
    std::filesystem::path const& outPath,
    int                          sampleRate,
    std::size_t                  totalFrames,
    int16_t                      leftSample,
    int16_t                      rightSample
) {
    std::string const utf8Path = core::util::pathToUtf8(outPath);

    AVFormatContext* rawOutCtx = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&rawOutCtx, nullptr, "matroska", utf8Path.c_str()), 0);
    ASSERT_NE(rawOutCtx, nullptr);
    media::AvFormatOutputPtr outCtx(rawOutCtx);

    AVCodec const* encoder = avcodec_find_encoder(AV_CODEC_ID_FLAC);
    ASSERT_NE(encoder, nullptr);

    AVStream* stream = avformat_new_stream(outCtx.get(), nullptr);
    ASSERT_NE(stream, nullptr);

    media::AvCodecContextPtr encCtx(avcodec_alloc_context3(encoder));
    ASSERT_NE(encCtx, nullptr);

    encCtx->sample_rate = sampleRate;
    encCtx->sample_fmt  = AV_SAMPLE_FMT_S16;
    encCtx->time_base   = AVRational{1, sampleRate};
    av_channel_layout_default(&encCtx->ch_layout, 2);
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

    media::AvPacketPtr pkt(av_packet_alloc());
    media::AvFramePtr  frame(av_frame_alloc());
    ASSERT_NE(pkt, nullptr);
    ASSERT_NE(frame, nullptr);

    auto drainPackets = [&]() {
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

    std::size_t const frameSize = encCtx->frame_size > 0 ? static_cast<std::size_t>(encCtx->frame_size) : 1024u;
    std::size_t       written   = 0u;
    while (written < totalFrames) {
        int const chunk    = static_cast<int>(std::min(frameSize, totalFrames - written));
        frame->nb_samples  = chunk;
        frame->format      = encCtx->sample_fmt;
        frame->sample_rate = sampleRate;
        ASSERT_GE(av_channel_layout_copy(&frame->ch_layout, &encCtx->ch_layout), 0);
        ASSERT_GE(av_frame_get_buffer(frame.get(), 0), 0);

        auto* dst = reinterpret_cast<int16_t*>(frame->data[0]);
        for (int i = 0; i < chunk; ++i) {
            dst[i * 2]     = leftSample;
            dst[i * 2 + 1] = rightSample;
        }
        frame->pts  = static_cast<int64_t>(written);
        written    += static_cast<std::size_t>(chunk);

        ASSERT_GE(avcodec_send_frame(encCtx.get(), frame.get()), 0);
        av_frame_unref(frame.get());
        drainPackets();
    }

    ASSERT_GE(avcodec_send_frame(encCtx.get(), nullptr), 0);
    drainPackets();
    ASSERT_GE(av_write_trailer(outCtx.get()), 0);
}

TEST(ProcessExportCoreTest, ExternalAudioCacheDecodesWavAndFfmpegPipeAndMixes) {
    ScopedTempDir const                                           tempDir("external_audio_cache");
    FakePlatformHost                                              host(tempDir.path());
    ScopedFakePlatformHost                                        hostGuard(host);
    audio::external::AvAudioFileDecoder                           avDecoder;
    ports::ScopedPortRegistration<ports::IAudioFileDecoder> const audioDecoderGuard(
        &avDecoder,
        &ports::tryAudioFileDecoder,
        &ports::setAudioFileDecoder
    );
    ScopedCoreTeardown teardown;

    constexpr std::size_t wavFrames = 4800u;
    auto const            wavPath   = tempDir.child("game_sidecar.wav");
    {
        WavWriter writer;
        ASSERT_TRUE(writer.open(wavPath, 2u));
        std::vector<float> samples(wavFrames * 2u);
        for (std::size_t i = 0; i < wavFrames; ++i) {
            samples[i * 2u]      = 0.2f;
            samples[i * 2u + 1u] = -0.2f;
        }
        writer.append(samples.data(), samples.size());
        writer.finalize();
    }

    auto const wavAsset = loadAudioFileSync(core::util::pathToUtf8(wavPath));
    ASSERT_NE(wavAsset, nullptr);
    EXPECT_EQ(wavAsset->state, AudioLoadState::Ready);
    EXPECT_EQ(wavAsset->frameCount(), static_cast<uint64_t>(wavFrames));
    ASSERT_GE(wavAsset->pcmInterleaved.size(), std::size_t{2});
    EXPECT_NEAR(wavAsset->pcmInterleaved[0], 0.2f, 1e-5f);
    EXPECT_NEAR(wavAsset->pcmInterleaved[1], -0.2f, 1e-5f);
    EXPECT_FALSE(wavAsset->peakEnvelope.empty());

    constexpr std::size_t mkaFrames = 4800u;
    auto const            mkaPath   = tempDir.child("bgm.mka");
    writeConstantFlacMka(mkaPath, 48000, mkaFrames, int16_t{16384}, int16_t{-8192});

    auto const decodedAsset = loadAudioFileSync(core::util::pathToUtf8(mkaPath));
    ASSERT_NE(decodedAsset, nullptr);
    EXPECT_EQ(decodedAsset->state, AudioLoadState::Ready);
    EXPECT_EQ(decodedAsset->frameCount(), static_cast<uint64_t>(mkaFrames));
    ASSERT_GE(decodedAsset->pcmInterleaved.size(), mkaFrames * 2u);
    EXPECT_NEAR(decodedAsset->pcmInterleaved[0], 0.5f, 1e-4f);
    EXPECT_NEAR(decodedAsset->pcmInterleaved[1], -0.25f, 1e-4f);
    EXPECT_NEAR(decodedAsset->pcmInterleaved[(mkaFrames - 1u) * 2u], 0.5f, 1e-4f);
    EXPECT_NEAR(decodedAsset->pcmInterleaved[(mkaFrames - 1u) * 2u + 1u], -0.25f, 1e-4f);
    EXPECT_NEAR(decodedAsset->durationSeconds, 0.1, 1e-4);
    EXPECT_FALSE(decodedAsset->peakEnvelope.empty());

    CompiledExportPlan plan;
    plan.settings.frameRate   = {60, 1};
    plan.settings.audioStereo = true;
    plan.frameCount           = 6;
    CompiledExportSegment segment;
    segment.inTick               = 0;
    segment.outTick              = 2;
    segment.firstFrame           = 0;
    segment.frameCount           = 6;
    segment.replayStartNumerator = 0;
    segment.replayStepNumerator  = 1;
    segment.replayDenominator    = 3;
    plan.segments.push_back(segment);

    AudioTrack track;
    track.id      = "track-1";
    track.enabled = true;
    track.muted   = false;
    track.volume  = 0.5f;
    AudioClip clip;
    clip.id              = "clip-1";
    clip.filePath        = core::util::pathToUtf8(mkaPath);
    clip.startTick       = 0;
    clip.durationSeconds = 0.1;
    clip.volume          = 1.0f;
    clip.muted           = false;
    track.clips.push_back(clip);

    auto const mixedPath = tempDir.child("mixed.wav");
    ASSERT_TRUE(mixExternalAudioForExport(plan, {track}, wavPath, mixedPath));
    ASSERT_TRUE(std::filesystem::is_regular_file(mixedPath));
    EXPECT_GT(std::filesystem::file_size(mixedPath), std::uintmax_t{44});
}

class TestAudioDecoder final : public ports::IAudioFileDecoder {
public:
    std::optional<std::string>
    decodeFile(std::filesystem::path const&, ports::DecodedPcmStream& stream, uint64_t) const override {
        int const call = ++calls;
        if (call == 1) {
            exited.set_value_at_thread_exit();
            entered.set_value();
            if (release.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
                timedOut = true;
                return "Decoder release timed out";
            }
        }
        stream.sampleRate = 48000;
        stream.channels   = 2;
        stream.pcmInterleaved.assign(96000, call == 1 ? 0.25f : 0.5f);
        return std::nullopt;
    }

    mutable std::atomic<int>   calls{0};
    mutable std::atomic<bool>  timedOut{false};
    mutable std::promise<void> entered;
    mutable std::promise<void> exited;
    std::shared_future<void>   release;
};

class ScopedPcmAudioOutputGuard {
public:
    explicit ScopedPcmAudioOutputGuard(ports::IPcmAudioOutput* output) noexcept
    : mPrevious(ports::tryPcmAudioOutput()) {
        shutdownPreview();
        ports::setPcmAudioOutput(output);
        startupPreview();
    }

    ~ScopedPcmAudioOutputGuard() {
        shutdownPreview();
        ports::setPcmAudioOutput(mPrevious);
        startupPreview();
    }

    ScopedPcmAudioOutputGuard(ScopedPcmAudioOutputGuard const&)            = delete;
    ScopedPcmAudioOutputGuard& operator=(ScopedPcmAudioOutputGuard const&) = delete;

private:
    ports::IPcmAudioOutput* mPrevious{nullptr};
};

class FakePcmAudioOutput final : public ports::IPcmAudioOutput {
public:
    [[nodiscard]] bool isOpen() const noexcept override { return mOpen; }

    [[nodiscard]] bool open(ports::PcmAudioSpec const& spec) override {
        lastSpec    = spec;
        bufferCount = spec.bufferCount;
        inFlight    = 0;
        mOpen       = true;
        ++openCount;
        return true;
    }

    void close() override {
        if (mOpen) {
            mOpen    = false;
            inFlight = 0;
            ++closeCount;
        }
    }

    void reset() override {
        ++resetCount;
        inFlight = 0;
    }

    void reclaimCompleted() override {}

    [[nodiscard]] std::size_t inFlightCount() const noexcept override { return inFlight; }

    [[nodiscard]] std::size_t availableSlotCount() const noexcept override {
        if (!mOpen || inFlight >= bufferCount) {
            return 0;
        }
        return bufferCount - inFlight;
    }

    [[nodiscard]] bool submitBuffer(int16_t const* pcmInterleaved, std::size_t sampleCount) override {
        ++submitCount;
        if (!mOpen || inFlight >= bufferCount) {
            return false;
        }
        if (failOnSubmitCall != 0 && submitCount == failOnSubmitCall) {
            return false;
        }
        ++inFlight;
        submittedBuffers.emplace_back(pcmInterleaved, pcmInterleaved + sampleCount);
        return true;
    }

    void completeBuffers(std::size_t count) noexcept { inFlight = (count >= inFlight) ? 0 : (inFlight - count); }

    ports::PcmAudioSpec               lastSpec{};
    int                               openCount{0};
    int                               resetCount{0};
    int                               closeCount{0};
    int                               submitCount{0};
    int                               failOnSubmitCall{0};
    std::size_t                       inFlight{0};
    std::size_t                       bufferCount{0};
    std::vector<std::vector<int16_t>> submittedBuffers;

private:
    bool mOpen{false};
};

bool writeConstantStereoWav(
    std::filesystem::path const& path,
    std::size_t                  frameCount,
    float                        leftValue,
    float                        rightValue
) {
    WavWriter writer;
    if (!writer.open(path, 2u)) {
        return false;
    }
    std::vector<float> samples(frameCount * 2u);
    for (std::size_t i = 0; i < frameCount; ++i) {
        samples[i * 2u]      = leftValue;
        samples[i * 2u + 1u] = rightValue;
    }
    writer.append(samples.data(), samples.size());
    writer.finalize();
    return true;
}

bool waitForAudioAssetReady(std::string const& utf8Path, std::chrono::milliseconds timeout) {
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto const asset = getOrRequestAudioAsset(utf8Path);
        if (asset && asset->state == AudioLoadState::Ready) {
            return true;
        }
        if (asset && asset->state == AudioLoadState::Failed) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    auto const asset = getOrRequestAudioAsset(utf8Path);
    return asset && asset->state == AudioLoadState::Ready;
}

TEST(ProcessExportCoreTest, ConcurrentShutdownRejectsRequestsUntilBlockedWorkerHasExited) {
    ScopedTempDir const    tempDir("external_audio_shutdown");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    auto const             blockedFile = tempDir.child("blocked.ogg");
    auto const             lateFile    = tempDir.child("late.ogg");
    writeTextFile(blockedFile, "OggS dummy non-WAV bytes");
    writeTextFile(lateFile, "OggS dummy non-WAV bytes");
    auto const blockedPath = core::util::pathToUtf8(blockedFile);
    auto const latePath    = core::util::pathToUtf8(lateFile);

    TestAudioDecoder   decoder;
    std::promise<void> release;
    decoder.release = release.get_future().share();
    ports::ScopedPortRegistration<ports::IAudioFileDecoder> const decoderGuard(
        &decoder,
        &ports::tryAudioFileDecoder,
        &ports::setAudioFileDecoder
    );
    ScopedCoreTeardown teardown;
    auto const         exited  = decoder.exited.get_future().share();
    auto const         pending = getOrRequestAudioAsset(blockedPath);
    ASSERT_TRUE(pending && pending->state == AudioLoadState::Pending);
    ASSERT_EQ(decoder.entered.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);

    auto shutdown = [&] {
        shutdownAudioCache();
        return exited.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    };
    auto rejectedUncached = [&] {
        auto rejected = getOrRequestAudioAsset(latePath);
        if (!rejected || rejected->state != AudioLoadState::Failed) return false;
        std::weak_ptr<DecodedAudioAsset const> weak = rejected;
        rejected.reset();
        return weak.expired();
    };
    auto first = std::async(std::launch::async, shutdown);
    auto late  = std::async(std::launch::async, [&] {
        // Probe the existing key until admission closes, without queuing a second decode.
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            auto const probe = getOrRequestAudioAsset(blockedPath);
            if (probe && probe->state == AudioLoadState::Failed) return rejectedUncached();
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    });
    EXPECT_EQ(late.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    std::promise<void> secondStarted;
    auto               second = std::async(std::launch::async, [&] {
        secondStarted.set_value();
        return shutdown();
    });
    secondStarted.get_future().wait();
    EXPECT_EQ(second.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    EXPECT_EQ(first.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    release.set_value();
    EXPECT_TRUE(late.get());
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(second.get());
    EXPECT_FALSE(decoder.timedOut.load());
    EXPECT_TRUE(rejectedUncached());
    EXPECT_EQ(decoder.calls.load(), 1);

    startupAudioCache();
    auto const fresh = getOrRequestAudioAsset(blockedPath);
    ASSERT_TRUE(fresh && fresh != pending && fresh->state == AudioLoadState::Pending);
    ASSERT_TRUE(waitForAudioAssetReady(blockedPath, std::chrono::seconds(2)));
    auto const ready = getOrRequestAudioAsset(blockedPath);
    ASSERT_TRUE(ready && ready->frameCount() > 0);
    EXPECT_FLOAT_EQ(ready->pcmInterleaved.front(), 0.5f);
    ASSERT_TRUE(waitForAudioAssetReady(latePath, std::chrono::seconds(2)));
    EXPECT_EQ(decoder.calls.load(), 3);
}

EditorStateExt makeExternalAudioPreviewProject(std::string const& wavUtf8Path, double clipDurationSeconds) {
    EditorStateExt project{};
    project.totalTicks = 200;

    AudioTrack track{};
    track.id      = "preview-track-1";
    track.enabled = true;
    track.muted   = false;
    track.volume  = 1.0f;

    AudioClip clip{};
    clip.id              = "preview-clip-1";
    clip.filePath        = wavUtf8Path;
    clip.startTick       = 0;
    clip.durationSeconds = clipDurationSeconds;
    clip.volume          = 1.0f;
    clip.muted           = false;

    track.clips.push_back(std::move(clip));
    project.audioTracks.push_back(std::move(track));
    return project;
}

TEST(ProcessExportCoreTest, ExternalAudioPreviewMixesWavAndReanchorsOnDrift) {
    ScopedTempDir          tempDir("playback_external_preview_mix_");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedCoreTeardown     teardown;

    constexpr std::size_t wavFrames = 48000u; // 1.0s at 48 kHz
    auto const            wavPath   = tempDir.child("preview_tone.wav");
    ASSERT_TRUE(writeConstantStereoWav(wavPath, wavFrames, 0.5f, -0.5f));

    std::string const wavUtf8 = core::util::pathToUtf8(wavPath);
    ASSERT_TRUE(waitForAudioAssetReady(wavUtf8, std::chrono::milliseconds(2000)));

    auto const project = makeExternalAudioPreviewProject(wavUtf8, 1.0);

    FakePcmAudioOutput        fakeOutput;
    ScopedPcmAudioOutputGuard outputGuard(&fakeOutput);

    updatePreview(project, 0.0L, true, false, false, 1.0f, false);

    EXPECT_TRUE(fakeOutput.isOpen());
    EXPECT_EQ(fakeOutput.openCount, 1);
    EXPECT_EQ(fakeOutput.lastSpec.sampleRate, 48000u);
    EXPECT_EQ(fakeOutput.lastSpec.channels, 2u);
    EXPECT_EQ(fakeOutput.lastSpec.bitsPerSample, 16u);
    EXPECT_EQ(fakeOutput.bufferCount, std::size_t{4});
    EXPECT_EQ(fakeOutput.inFlight, std::size_t{4});
    ASSERT_EQ(fakeOutput.submittedBuffers.size(), std::size_t{4});

    for (auto const& buffer : fakeOutput.submittedBuffers) {
        ASSERT_EQ(buffer.size(), std::size_t{960u * 2u});
        for (std::size_t f = 0; f < 960u; ++f) {
            EXPECT_GT(buffer[f * 2u], int16_t{0});
            EXPECT_LT(buffer[f * 2u + 1u], int16_t{0});
        }
    }

    int const resetCountAfterAnchor = fakeOutput.resetCount;
    fakeOutput.completeBuffers(1);
    updatePreview(project, 0.4L, true, false, false, 1.0f, false);

    EXPECT_EQ(fakeOutput.resetCount, resetCountAfterAnchor);
    EXPECT_EQ(fakeOutput.submittedBuffers.size(), std::size_t{5});
    EXPECT_EQ(fakeOutput.inFlight, std::size_t{4});

    updatePreview(project, 10.4L, true, false, false, 1.0f, false);

    EXPECT_EQ(fakeOutput.resetCount, resetCountAfterAnchor + 1);
    EXPECT_EQ(fakeOutput.submittedBuffers.size(), std::size_t{9});
    EXPECT_EQ(fakeOutput.inFlight, std::size_t{4});

    int const resetCountBeforeStop = fakeOutput.resetCount;
    stopPreview();
    EXPECT_EQ(fakeOutput.resetCount, resetCountBeforeStop + 1);
    EXPECT_EQ(fakeOutput.inFlight, std::size_t{0});

    shutdownPreview();
    EXPECT_EQ(fakeOutput.closeCount, 1);
    EXPECT_FALSE(fakeOutput.isOpen());
}

TEST(ProcessExportCoreTest, ExternalAudioPreviewClosesDeviceOnSubmitFailure) {
    ScopedTempDir          tempDir("playback_external_preview_fail_");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    ScopedCoreTeardown     teardown;

    constexpr std::size_t wavFrames = 4800u; // 0.1s at 48 kHz
    auto const            wavPath   = tempDir.child("preview_short.wav");
    ASSERT_TRUE(writeConstantStereoWav(wavPath, wavFrames, 0.5f, -0.5f));

    std::string const wavUtf8 = core::util::pathToUtf8(wavPath);
    ASSERT_TRUE(waitForAudioAssetReady(wavUtf8, std::chrono::milliseconds(2000)));

    auto const project = makeExternalAudioPreviewProject(wavUtf8, 0.1);

    FakePcmAudioOutput fakeOutput;
    fakeOutput.failOnSubmitCall = 2;
    ScopedPcmAudioOutputGuard outputGuard(&fakeOutput);

    updatePreview(project, 0.0L, true, false, false, 1.0f, false);

    EXPECT_EQ(fakeOutput.openCount, 1);
    EXPECT_EQ(fakeOutput.submitCount, 2);
    EXPECT_EQ(fakeOutput.submittedBuffers.size(), std::size_t{1});
    EXPECT_EQ(fakeOutput.closeCount, 1);
    EXPECT_FALSE(fakeOutput.isOpen());
    EXPECT_EQ(fakeOutput.inFlight, std::size_t{0});
}

} // namespace
} // namespace playback

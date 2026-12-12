#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExportAudioWav.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EcoModeJournal.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/media/AvRaii.h"
#include "playback/ports/PcmAudioOutput.h"

extern "C" {
#include <libavutil/channel_layout.h>
}
#include "playback/ports/ProcessIdentity.h"
#include "playback/ports/ProcessRunner.h"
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
using audio::external::setFfmpegSearchDirectory;
using audio::external::shutdownAudioCache;
using audio::external::shutdownPreview;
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

class ScopedProcessRunnerGuard {
public:
    explicit ScopedProcessRunnerGuard(ports::IProcessRunner* runner) noexcept : mPrevious(ports::tryProcessRunner()) {
        ports::setProcessRunner(runner);
    }

    ~ScopedProcessRunnerGuard() { ports::setProcessRunner(mPrevious); }

    ScopedProcessRunnerGuard(ScopedProcessRunnerGuard const&)            = delete;
    ScopedProcessRunnerGuard& operator=(ScopedProcessRunnerGuard const&) = delete;

private:
    ports::IProcessRunner* mPrevious{nullptr};
};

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
    ScopedCoreTeardown() { stopEncoderDetection(); }

    ~ScopedCoreTeardown() {
        stopEncoderDetection();
        shutdownAudioCache();
        setFfmpegSearchDirectory({});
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

class FakeProcessRunner final : public ports::IProcessRunner {
public:
    using RunSyncHandler     = std::function<std::optional<uint32_t>(
        std::filesystem::path const&,
        std::vector<std::string> const&,
        std::filesystem::path const&,
        uint32_t
    )>;
    using SpawnStdinHandler  = std::function<std::unique_ptr<ports::IProcessStdinPipe>(
        std::filesystem::path const&,
        std::vector<std::string> const&,
        std::filesystem::path const&,
        std::string&
    )>;
    using SpawnStdoutHandler = std::function<std::unique_ptr<
        ports::IProcessStdoutPipe>(std::filesystem::path const&, std::vector<std::string> const&, std::string&)>;

    [[nodiscard]] std::optional<std::filesystem::path>
    locateFfmpeg(std::filesystem::path const& /*extraSearchDir*/) const override {
        return ffmpegPath;
    }

    [[nodiscard]] std::optional<uint32_t> runSync(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::filesystem::path const&    logPath,
        uint32_t                        timeoutMs
    ) const override {
        if (onRunSync) {
            return onRunSync(executable, args, logPath, timeoutMs);
        }
        return std::nullopt;
    }

    [[nodiscard]] std::unique_ptr<ports::IProcessStdinPipe> spawnWithStdin(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::filesystem::path const&    logPath,
        std::string&                    error
    ) const override {
        if (onSpawnStdin) {
            return onSpawnStdin(executable, args, logPath, error);
        }
        error = "spawnWithStdin not configured";
        return nullptr;
    }

    [[nodiscard]] std::unique_ptr<ports::IProcessStdoutPipe> spawnWithStdout(
        std::filesystem::path const&    executable,
        std::vector<std::string> const& args,
        std::string&                    error
    ) const override {
        if (onSpawnStdout) {
            return onSpawnStdout(executable, args, error);
        }
        error = "spawnWithStdout not configured";
        return nullptr;
    }

    std::optional<std::filesystem::path> ffmpegPath;
    RunSyncHandler                       onRunSync;
    SpawnStdinHandler                    onSpawnStdin;
    SpawnStdoutHandler                   onSpawnStdout;
};

struct RecordingStdinPipeState {
    std::mutex            mutex;
    std::size_t           pipedBytes{0};
    bool                  inputClosed{false};
    bool                  terminated{false};
    std::filesystem::path tempOutputPath;
    std::string           outputPayload{"fake-mp4-stream"};
};

class RecordingStdinPipe final : public ports::IProcessStdinPipe {
public:
    explicit RecordingStdinPipe(std::shared_ptr<RecordingStdinPipeState> state) : mState(std::move(state)) {}

    [[nodiscard]] bool write(std::byte const* /*data*/, std::size_t size, std::string& /*error*/) override {
        std::lock_guard lock(mState->mutex);
        mState->pipedBytes += size;
        return true;
    }

    void closeInput() override {
        std::filesystem::path targetPath;
        std::string           payload;
        {
            std::lock_guard lock(mState->mutex);
            mState->inputClosed = true;
            targetPath          = mState->tempOutputPath;
            payload             = mState->outputPayload;
        }
        if (!targetPath.empty()) {
            std::ofstream out(targetPath, std::ios::binary | std::ios::trunc);
            out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }
    }

    void terminate() override {
        std::lock_guard lock(mState->mutex);
        mState->terminated = true;
    }

    [[nodiscard]] uint32_t waitForExit(uint32_t /*timeoutMs*/, bool& timedOut) override {
        timedOut = false;
        return 0u;
    }

    [[nodiscard]] uint64_t processId() const noexcept override { return 7777u; }

private:
    std::shared_ptr<RecordingStdinPipeState> mState;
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

TEST(ProcessExportCoreTest, ExportAudioMuxerInvokesRunnerAndReplacesVideo) {
    ScopedTempDir const    tempDir("export_audio_muxer");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    FakeProcessRunner      runner;
    runner.ffmpegPath = tempDir.child("fake-ffmpeg");
    ScopedProcessRunnerGuard runnerGuard(&runner);
    ScopedCoreTeardown       teardown;

    auto const videoPath  = tempDir.child("clip.mp4");
    auto const sidecarWav = tempDir.child("clip.wav");
    writeTextFile(videoPath, "silent-video-content");
    writeTextFile(sidecarWav, "sidecar-wav-content");

    bool                     shouldSucceed = false;
    std::vector<std::string> lastArgs;
    runner.onRunSync = [&](std::filesystem::path const& /*executable*/,
                           std::vector<std::string> const& args,
                           std::filesystem::path const&    logPath,
                           uint32_t /*timeoutMs*/) -> std::optional<uint32_t> {
        lastArgs = args;
        if (!shouldSucceed) {
            writeTextFile(logPath, "simulated mux failure\n");
            return 1u;
        }
        if (!args.empty()) {
            writeTextFile(core::util::utf8ToPath(args.back()), "muxed-video-content");
        }
        return 0u;
    };

    EXPECT_FALSE(muxAudioIntoVideo(videoPath, sidecarWav, ExportContainer::Mp4, AudioCodec::Aac, 192u));
    EXPECT_EQ(readTextFile(videoPath), "silent-video-content");
    EXPECT_TRUE(std::filesystem::is_regular_file(sidecarWav));
    EXPECT_EQ(readTextFile(sidecarWav), "sidecar-wav-content");

    shouldSucceed = true;
    ASSERT_TRUE(muxAudioIntoVideo(videoPath, sidecarWav, ExportContainer::Mp4, AudioCodec::Aac, 192u));
    ASSERT_FALSE(lastArgs.empty());
    EXPECT_TRUE(lastArgs.back().ends_with(".mux.mp4"));
    EXPECT_EQ(readTextFile(videoPath), "muxed-video-content");
    EXPECT_FALSE(std::filesystem::exists(sidecarWav));
}

TEST(ProcessExportCoreTest, EncoderDetectionParsesListingAndProbesHardware) {
    ScopedTempDir const    tempDir("encoder_detection");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    FakeProcessIdentity    identity;
    identity.currentStamp = ports::ProcessStamp{4242u, 9001u, tempDir.child("game.exe")};
    ScopedProcessIdentityGuard identityGuard(&identity);
    FakeProcessRunner          runner;
    runner.ffmpegPath = tempDir.child("fake-ffmpeg");
    std::atomic<int> nvencProbes{0};

    runner.onRunSync = [&](std::filesystem::path const& /*executable*/,
                           std::vector<std::string> const& args,
                           std::filesystem::path const&    logPath,
                           uint32_t /*timeoutMs*/) -> std::optional<uint32_t> {
        bool const isListing = std::find(args.begin(), args.end(), "-encoders") != args.end();
        if (isListing) {
            writeTextFile(
                logPath,
                "Encoders:\n"
                " V..... = Video\n"
                " ------\n"
                " V....D libx264              libx264 H.264 / AVC\n"
                " V....D h264_nvenc           NVIDIA NVENC H.264 encoder\n"
                " V....D h264_amf             AMD AMF H.264 encoder\n"
            );
            return 0u;
        }
        auto const codecIt = std::find(args.begin(), args.end(), "-c:v");
        if (codecIt != args.end() && std::next(codecIt) != args.end() && *std::next(codecIt) == "h264_nvenc") {
            nvencProbes.fetch_add(1, std::memory_order_relaxed);
            return 0u;
        }
        return 1u;
    };

    ScopedProcessRunnerGuard runnerGuard(&runner);
    ScopedCoreTeardown       teardown;

    startEncoderDetection();
    auto const caps = waitForEncoderCapabilities(std::chrono::milliseconds(2000));
    ASSERT_TRUE(caps.has_value());
    EXPECT_TRUE(caps->has("libx264"));
    EXPECT_TRUE(caps->has("h264_nvenc"));
    EXPECT_FALSE(caps->has("h264_amf"));
    EXPECT_EQ(nvencProbes.load(std::memory_order_relaxed), 1);

    stopEncoderDetection();
    ports::setProcessRunner(nullptr);
    auto const resetCaps = detectedEncoderCapabilities();
    ASSERT_TRUE(resetCaps.has_value());
    EXPECT_TRUE(resetCaps->has("libx264"));
    EXPECT_FALSE(resetCaps->has("h264_nvenc"));
}

TEST(ProcessExportCoreTest, FfmpegVideoWriterPipesRgbaAndCommitsOutput) {
    ScopedTempDir const    tempDir("ffmpeg_video_writer");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    FakeProcessIdentity    identity;
    identity.currentStamp = ports::ProcessStamp{5252u, 9002u, tempDir.child("game.exe")};
    ScopedProcessIdentityGuard identityGuard(&identity);
    FakeProcessRunner          runner;
    runner.ffmpegPath = tempDir.child("fake-ffmpeg");
    auto pipeState    = std::make_shared<RecordingStdinPipeState>();

    runner.onRunSync = [](std::filesystem::path const& /*executable*/,
                          std::vector<std::string> const& args,
                          std::filesystem::path const&    logPath,
                          uint32_t /*timeoutMs*/) -> std::optional<uint32_t> {
        if (std::find(args.begin(), args.end(), "-encoders") != args.end()) {
            writeTextFile(
                logPath,
                "Encoders:\n"
                " ------\n"
                " V....D libx264              libx264 H.264 / AVC\n"
            );
            return 0u;
        }
        return 1u;
    };

    runner.onSpawnStdin = [&](std::filesystem::path const& /*executable*/,
                              std::vector<std::string> const& args,
                              std::filesystem::path const& /*logPath*/,
                              std::string& error) -> std::unique_ptr<ports::IProcessStdinPipe> {
        if (args.empty()) {
            error = "missing output path";
            return nullptr;
        }
        {
            std::lock_guard lock(pipeState->mutex);
            pipeState->tempOutputPath = core::util::utf8ToPath(args.back());
        }
        return std::make_unique<RecordingStdinPipe>(pipeState);
    };

    ScopedProcessRunnerGuard runnerGuard(&runner);
    ScopedCoreTeardown       teardown;

    ASSERT_TRUE(FfmpegVideoWriter::isAvailable());

    constexpr uint32_t width      = 4u;
    constexpr uint32_t height     = 2u;
    auto const         outputPath = tempDir.child("export.mp4");
    auto const         tempPath   = tempDir.child("export.part.mp4");

    CompiledExportPlan plan;
    plan.settings.outputDirectory       = tempDir.path();
    plan.settings.outputName            = "export";
    plan.settings.frameRate             = {60, 1};
    plan.settings.resolutionX           = width;
    plan.settings.resolutionY           = height;
    plan.settings.container             = ExportContainer::Mp4;
    plan.settings.videoCodec            = ExportVideoCodec::H264;
    plan.settings.encoder               = ExportEncoderBackend::Software;
    plan.settings.transparentBackground = false;
    plan.outputPath                     = outputPath;
    plan.frameCount                     = 2;

    FfmpegVideoWriter writer(2u);
    ASSERT_TRUE(writer.open(plan));

    auto frame0 = makeRgbaFrame(0u, width, height, 0x11u);
    auto frame1 = makeRgbaFrame(1u, width, height, 0x22u);
    EXPECT_EQ(writer.trySubmit(frame0), FrameWriterSubmitResult::Accepted);
    EXPECT_EQ(writer.trySubmit(frame1), FrameWriterSubmitResult::Accepted);
    ASSERT_TRUE(writer.requestFinish());
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Completed);
    EXPECT_EQ(done.error, ExportError::None);
    EXPECT_EQ(done.submittedFrames, 2u);
    EXPECT_EQ(done.writtenFrames, 2u);
    EXPECT_TRUE(std::filesystem::is_regular_file(outputPath));
    EXPECT_EQ(readTextFile(outputPath), "fake-mp4-stream");
    EXPECT_FALSE(std::filesystem::exists(tempPath));

    {
        std::lock_guard lock(pipeState->mutex);
        EXPECT_TRUE(pipeState->inputClosed);
        EXPECT_EQ(pipeState->pipedBytes, static_cast<std::size_t>(2u) * width * height * 4u);
    }

    // Wait for the background encoder detection triggered by open() to finish before destroying the fake runner.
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
    ScopedTempDir const    tempDir("external_audio_cache");
    FakePlatformHost       host(tempDir.path());
    ScopedFakePlatformHost hostGuard(host);
    FakeProcessRunner      runner;
    runner.ffmpegPath = tempDir.child("fake-ffmpeg");
    ScopedProcessRunnerGuard runnerGuard(&runner);
    ScopedCoreTeardown       teardown;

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

class ScopedPcmAudioOutputGuard {
public:
    explicit ScopedPcmAudioOutputGuard(ports::IPcmAudioOutput* output) noexcept
    : mPrevious(ports::tryPcmAudioOutput()) {
        shutdownPreview();
        ports::setPcmAudioOutput(output);
    }

    ~ScopedPcmAudioOutputGuard() {
        shutdownPreview();
        ports::setPcmAudioOutput(mPrevious);
        shutdownAudioCache();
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

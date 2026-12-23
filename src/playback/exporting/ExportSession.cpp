#include "ExportSession.h"

#include "ExportActivity.h"

#include "ExportPresets.h"
#include "FfmpegVideoWriter.h"
#include "PngSequenceWriter.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExportAudioWav.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/exporting/ExportAudioLedger.h"
#include "playback/utils/PathUtf8.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/TransparentBackground.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/io/FilePublication.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/utils/Log.h"
#include <mutex>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <string_view>
#include <system_error>
#include <utility>

namespace playback::exporting {

namespace {

// Deeper than the in-flight capture count so a full writer queue does not stall the next arm.
constexpr uint32_t ExportCaptureCapacity = 6;

// Both the capture and mixer write a fixed 44-byte PCM/float WAV header. Check the closed file, not just the receipt.
std::string audioWavError(std::filesystem::path const& path, CompiledExportPlan const& plan) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec))) return "missing WAV file";
    auto const size = std::filesystem::file_size(path, ec);
    if (ec || size <= 44) return "empty or truncated WAV file";
    std::ifstream        file(path, std::ios::binary);
    std::array<char, 44> header{};
    if (!file.read(header.data(), header.size()) || file.peek() == std::ifstream::traits_type::eof()) {
        return "unreadable WAV file";
    }
    auto const word = [&](size_t offset) {
        uint32_t value{};
        std::memcpy(&value, header.data() + offset, sizeof(value));
        return value;
    };
    auto const             format   = word(20) & 0xffff;
    auto const             channels = word(20) >> 16;
    auto const             stride   = word(32) & 0xffff;
    auto const             bits     = word(32) >> 16;
    std::string_view const bytes(header.data(), header.size());
    if (bytes.substr(0, 4) != "RIFF" || word(4) != size - 8 || bytes.substr(8, 8) != "WAVEfmt " || word(16) != 16
        || bytes.substr(36, 4) != "data" || word(40) != size - 44) {
        return "invalid WAV header or data size";
    }
    constexpr auto sampleRate       = core::exporting::kDefaultAudioSampleRate;
    auto const     expectedChannels = plan.settings.audioStereo ? 2u : 1u;
    if (word(24) != sampleRate || channels != expectedChannels) {
        return std::format(
            "expected {} Hz and {} channel(s), got {} Hz and {} channel(s)",
            sampleRate,
            expectedChannels,
            word(24),
            channels
        );
    }
    if (!bits || bits > 32 || bits % 8 || (format != 1 && !(format == 3 && bits == 32))
        || stride != channels * (bits / 8) || word(28) != sampleRate * stride || word(40) % stride) {
        return "invalid WAV encoding, byte rate or sample alignment";
    }
    auto const&                        fps = plan.settings.frameRate;
    core::exporting::ExportAudioLedger ledger;
    ledger.reset(fps.numerator, fps.denominator, plan.settings.audioStereo);
    auto const expected = ledger.idealSamples(static_cast<int64_t>(plan.frameCount));
    auto const actual   = word(40) / stride;
    if (actual != expected) return std::format("expected {} sample frames, got {}", expected, actual);
    return {};
}

// The encoder the video writer picks for these settings, with the same software fallback.
std::string resolvedEncoder(ExportSettings const& settings) {
    bool const alpha   = settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec);
    auto       encoder = resolveEncoder(settings.videoCodec, settings.encoder, encoderCapabilitiesOrSoftware(), alpha);
    if (encoder.empty()) encoder = encoderNameFor(settings.videoCodec, ExportEncoderBackend::Software);
    return encoder;
}

void updateExportActivity(bool active, core::replay::Replayer const& replay) {
    if (setExportActivityActive(active) && replay.isActive()) replay.publishCompatSnapshot();
}

// The writer requires a nonexistent output. Reserve its directory atomically, leaving the filename free.
std::filesystem::path reserveVideoStage(std::filesystem::path const& parent, std::error_code& ec) {
    static std::atomic<uint64_t> sequence{};
    std::filesystem::create_directories(parent, ec);
    if (ec) return {};
    auto const token = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto const stage = parent / std::format(".playback_video_stage_{}_{}", token, sequence.fetch_add(1));
        if (std::filesystem::create_directory(stage, ec)) return stage;
        if (ec && ec != std::errc::file_exists) return {};
    }
    ec = std::make_error_code(std::errc::file_exists);
    return {};
}

bool isVideoStage(std::filesystem::path const& video, std::filesystem::path const& outputDirectory) {
    auto const stage = video.parent_path();
    return stage != outputDirectory && stage == outputDirectory / stage.filename()
        && stage.filename().u8string().starts_with(u8".playback_video_stage_");
}

void discardVideoStage(
    game::Context&               context,
    std::filesystem::path const& video,
    std::filesystem::path const& outputDirectory,
    bool                         videoOwned
) {
    if (!isVideoStage(video, outputDirectory)) return;
    auto const      stage = video.parent_path();
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(stage, ec))) return;
    if (videoOwned && std::filesystem::is_regular_file(std::filesystem::symlink_status(video, ec))) {
        std::filesystem::remove(video, ec);
    }
    // The writer cleans its own scratch. A leftover name, even video.part.*, is not proof of ownership.
    std::filesystem::remove(stage, ec);
    if (ec) log::warn(context, "Unable to remove private video stage: {}", ec.message());
}

// The compiled frames omit the part before the first segment. Bake its exact wall time into the
// export-only clip copy while the project's speed and timelapse keyframes are still available.
void trimExternalAudioToPlan(
    std::vector<state::editing::model::AudioTrack>& tracks,
    CompiledExportPlan const&                       plan,
    state::editing::model::EditorStateExt const&    project
) {
    if (tracks.empty() || plan.segments.empty() || plan.settings.timelapse
        || (!keyframe::hasActiveSpeedCurve(project) && !keyframe::hasActiveTimelapseTrack(project))) {
        return;
    }
    auto const                                firstTick = static_cast<int>(plan.segments.front().inTick);
    std::optional<keyframe::SpeedTimeMapping> mapping;
    for (auto& track : tracks) {
        for (auto& clip : track.clips) {
            if (clip.startTick >= firstTick) continue;
            if (!mapping) mapping.emplace(project, firstTick);
            double const elapsed = mapping->outputSecondsBetween(clip.startTick, firstTick);
            if (clip.durationSeconds > 0.0) {
                if (clip.durationSeconds <= elapsed) {
                    clip.muted = true;
                    continue;
                }
                clip.durationSeconds -= elapsed;
            }
            double const trim     = std::isfinite(clip.trimStartSeconds) ? std::max(0.0, clip.trimStartSeconds) : 0.0;
            clip.trimStartSeconds = trim + elapsed;
            clip.startTick        = firstTick;
        }
    }
}

uint64_t regularFileBytes(std::filesystem::path const& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec))) return 0;
    auto const size = std::filesystem::file_size(path, ec);
    return ec ? 0 : size;
}

uint64_t measureExportedVideoBytes(CompiledExportPlan const& plan) {
    if (plan.settings.format != ExportFormat::PngSequence) return regularFileBytes(plan.outputPath);
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(plan.outputPath, ec))) return 0;
    uint64_t totalBytes = 0;
    for (uint64_t index = 0; index < plan.frameCount; ++index) {
        auto const bytes = regularFileBytes(plan.outputPath / std::format("frame_{:06}.png", index));
        if (!bytes) return 0;
        totalBytes += bytes;
    }
    return totalBytes;
}

} // namespace

struct ExportSession::AudioJob {
    std::mutex                         mutex;
    std::deque<game::AudioChunk>       chunks;
    size_t                             queuedFrames{};
    bool                               invalid{};
    std::optional<game::AudioReceipt>  receipt;
    core::exporting::ExportAudioLedger ledger;
    audio::exportcap::WavWriter        wav;
    bool                               failed{};
    bool                               wavFinalizeOk{}, ticketMatch{};
    uint32_t                           observedSampleRate{};
    uint16_t                           observedChannels{};
    uint32_t                           phase{};
    std::array<float, 8>               lastFrame{};

    static constexpr auto outputRate = audio::exportcap::WavWriter::SampleRate;

    void resample(game::AudioChunk& chunk, bool newFormat) {
        auto const  rate     = chunk.format.sampleRate;
        auto const  channels = chunk.format.channels;
        auto const& input    = chunk.interleavedPcm;
        auto const  frames   = input.size() / channels;
        std::vector<float> output;
        output.reserve(((frames * outputRate + rate - 1) / rate) * channels);

        // Each input interval spans outputRate ticks. Keep the next output position exact across blocks.
        float const* previous = newFormat ? input.data() : lastFrame.data();
        if (newFormat) phase = outputRate;
        for (size_t i = 0; i < frames; ++i) {
            auto const* current = input.data() + i * channels;
            while (phase <= outputRate) {
                float const fraction = static_cast<float>(phase) / outputRate;
                for (size_t ch = 0; ch < channels; ++ch)
                    output.push_back(std::lerp(previous[ch], current[ch], fraction));
                phase += rate;
            }
            phase -= outputRate;
            previous = current;
        }
        std::copy_n(previous, channels, lastFrame.begin());
        chunk.interleavedPcm    = std::move(output);
        chunk.format.sampleRate = outputRate;
    }

    void enqueue(game::AudioChunk chunk) {
        std::lock_guard lock(mutex);
        if (invalid) return;
        auto const rate     = chunk.format.sampleRate;
        auto const channels = chunk.format.channels;
        invalid = !channels || channels > lastFrame.size() || rate < 22050 || rate > 192000
               || chunk.interleavedPcm.size() % channels != 0;
        if (!invalid && chunk.interleavedPcm.empty()) return;
        bool const newFormat = rate != observedSampleRate || channels != observedChannels;
        observedSampleRate   = rate;
        observedChannels     = channels;
        if (invalid) return;
        if (rate != outputRate) {
            resample(chunk, newFormat);
            if (chunk.interleavedPcm.empty()) return;
        }
        queuedFrames += chunk.interleavedPcm.size() / channels;
        chunks.emplace_back(std::move(chunk));
        // Warmup and pauses can outlast the mixer queue. Retain only recent audio.
        while (queuedFrames > 2 * audio::exportcap::WavWriter::SampleRate) {
            queuedFrames -= chunks.front().interleavedPcm.size() / chunks.front().format.channels;
            chunks.pop_front();
        }
    }
};

ExportSession::ExportSession(game::Context& context, core::replay::Replayer& replayer)
: ExportSession(game::host(context), replayer) {}

ExportSession::ExportSession(game::IPlatformHost& host, core::replay::Replayer& replayer)
: mHost(host),
  mReplay(replayer),
  mCoordinator(
      ExportCoordinatorPorts{
          [](ExportFormat format) -> std::unique_ptr<IFrameWriter> {
              if (format == ExportFormat::PngSequence) return std::make_unique<PngSequenceWriter>();
              return std::make_unique<FfmpegVideoWriter>();
          },
          [](ExportFormat format) {
              return format == ExportFormat::PngSequence
                  || (format == ExportFormat::Mp4Video && FfmpegVideoWriter::isAvailable());
          },
          [this](uint64_t index, bool cut, bool muted) { frameAccepted(index, cut, muted); }
      }
  ),
  mBoundary(mHost, replayer) {
    mCoordinator.setDeferCompletionAck(true);
}

ExportSession::~ExportSession() {
    if (!mStopped) resetExport();
}

bool ExportSession::isGameAudioCaptureAvailable() const {
    return audio::exportcap::isAvailable(mHost);
}

void ExportSession::frameAccepted(uint64_t index, bool cut, bool muted) {
    if (!mAudio || !mJob || !mPlan || mJob->failed) return;
    auto& job    = *mJob;
    auto& ledger = job.ledger;
    using core::exporting::AudioFrameTransition;
    auto transition = ledger.beginFrame(index, cut);
    if (transition == AudioFrameTransition::DuplicateIgnored) return;
    if (transition == AudioFrameTransition::FirstFrame) ledger.resetTimelineAfterFirstFrameFlush();
    if (transition == AudioFrameTransition::HardCut) {
        ledger.clearQueuedPcm();
        ledger.resetPadDebt();
    }
    ledger.commitFrameAccepted(index);
    auto const need = ledger.samplesNeededForCurrentFrame();
    auto const missing = static_cast<size_t>(std::max<int64_t>(0, need + ledger.padDebt() - ledger.queuedFrames()));
    auto const& fps = mPlan->settings.frameRate;
    bool const flush = transition == AudioFrameTransition::FirstFrame || transition == AudioFrameTransition::HardCut;
    auto const step = audio::exportcap::stepFrame(
        *mAudio,
        flush,
        static_cast<double>(fps.denominator) / fps.numerator,
        [&job, missing, flush] {
            std::lock_guard lock(job.mutex);
            // Never interpolate the first post-cut sample against the previous clip.
            if (flush && !job.queuedFrames && !job.invalid) job.observedSampleRate = 0;
            return !job.invalid && job.queuedFrames < missing;
        }
    );
    if (step == audio::exportcap::FrameStep::Failed) {
        job.failed = true;
        return;
    }
    bool const buffered = step == audio::exportcap::FrameStep::Buffered;
    std::deque<game::AudioChunk> chunks;
    size_t                       queued{};
    {
        std::lock_guard lock(job.mutex);
        chunks.swap(job.chunks);
        queued     = std::exchange(job.queuedFrames, 0);
        job.failed = job.invalid;
    }
    if (buffered && muted) {
        auto target = ledger.consumeMutedFrame(need);
        if (target && !job.wav.padTo(target)) job.failed = true;
        return;
    }
    // Discard wall-time excess from seek, pause and slow renders before consuming this frame's budget.
    auto const budget = static_cast<size_t>(std::max<int64_t>(0, need + ledger.padDebt()));
    size_t     skip   = buffered && queued > budget ? queued - budget : 0;
    for (auto const& chunk : chunks) {
        auto channels  = chunk.format.channels;
        auto frames    = chunk.interleavedPcm.size() / channels;
        auto drop      = std::min(frames, skip);
        skip          -= drop;
        if (drop < frames)
            ledger.pushCapturedBlock(chunk.interleavedPcm.data() + drop * channels, frames - drop, channels);
    }
    std::vector<float> samples;
    auto               slice = ledger.consumeCapturedFrame(need, samples);
    if (muted) {
        if (!job.wav.padTo(static_cast<uint64_t>(ledger.writtenSamples()))) job.failed = true;
        return;
    }
    if (!samples.empty() && !job.wav.append(samples.data(), samples.size())) job.failed = true;
    if (slice.padTargetTotalSamples && !job.wav.padTo(slice.padTargetTotalSamples)) job.failed = true;
}

bool ExportSession::beginAudioCapture() {
    if (!isGameAudioCaptureAvailable()) {
        failExport(ExportError::CaptureUnavailable, "Game audio capture is unavailable for this export");
        return false;
    }

    // Reserve a standalone WAV even for video; mux only after validating both outputs.
    auto const&     captureSettings = mPlan->settings;
    auto const      directory       = mPlan->outputPath.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        failExport(ExportError::CaptureUnavailable, "Cannot create the audio capture directory: " + ec.message());
        return false;
    }
    std::string error;
    auto        scratch = reserveUniqueScratchPath(directory / "playback", "capture", ".audio.wav", &error);
    if (!scratch) {
        failExport(ExportError::CaptureUnavailable, std::move(error));
        return false;
    }
    mTemporaryAudioCapture = std::move(*scratch);
    if (auto gain = mHost.audio().setMasterGain(std::nullopt); !game::isOk(gain)) {
        failExport(ExportError::CaptureUnavailable, game::errorOf(gain)->reason);
        return false;
    }
    mJob           = std::make_shared<AudioJob>();
    auto const fps = captureSettings.frameRate;
    mJob->ledger.reset(fps.numerator, fps.denominator, captureSettings.audioStereo);
    if (!mJob->wav.open(mTemporaryAudioCapture, captureSettings.audioStereo ? 2 : 1)) {
        failExport(ExportError::WriteFailed, "Cannot open game audio sidecar");
        return false;
    }
    auto ticket = audio::exportcap::startCapture(
        mHost,
        [job = mJob](game::AudioChunk chunk) { job->enqueue(std::move(chunk)); },
        [job = mJob](game::AudioReceipt receipt) {
            std::lock_guard lock(job->mutex);
            job->receipt = std::move(receipt);
        }
    );
    if (auto error = game::errorOf(ticket)) {
        failExport(ExportError::CaptureUnavailable, error->reason);
        return false;
    }
    mAudio = std::get<game::Ticket>(ticket);
    return true;
}

bool ExportSession::startExport(
    ExportSettings                               settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    if (mStopping || isExportActive() || !game::isOk(pollCleanup())) return false;
    mGameAudioCaptureRequested = false;
    discardAudioScratch();
    auto const rejectStart = [this](ExportError error, std::string message) {
        mCoordinator.fail(error, std::move(message));
        mPhase = Phase::Faulted;
        return false;
    };
    if (!isVideoExportAvailable())
        return rejectStart(ExportError::CaptureUnavailable, "Offline render, frame capture or export clock unavailable");
    if (!isExportFormatAvailable(exportFormatForContainer(settings.container)))
        return rejectStart(ExportError::WriterUnavailable, "Export writer unavailable");
    if (!mReplay.isActive()) {
        return rejectStart(ExportError::ReplayUnavailable, "A replay must be active before video export can start");
    }
    if (!mReplay.isReadyForExport()) {
        return rejectStart(
            ExportError::ReplayUnavailable,
            "The replay is still loading; wait for the replay scene to become ready before starting export"
        );
    }

    if (settings.transparentBackground) {
        if (auto const block = queryTransparentBackground(settings, mReplay.capabilities().supportsSolidSky);
            block != TransparentBackgroundBlock::None) {
            return rejectStart(ExportError::InvalidSettings, transparentBackgroundBlockMessage(block));
        }
    }

    auto const outputDirectory = settings.outputDirectory;
    bool const gameAudio       = settings.audio && (!settings.timelapse || keyframe::hasActiveTimelapseTrack(project));
    if (gameAudio && !isGameAudioCaptureAvailable())
        return rejectStart(ExportError::CaptureUnavailable, "Game audio unavailable");
    bool const externalAudio = settings.externalAudio && audio::external::hasPlayableExternalAudio(project.audioTracks);
    settings.format          = exportFormatForContainer(settings.container);
    bool const stageVideo    = settings.format == ExportFormat::Mp4Video && containerMuxesAudio(settings.container)
                         && (gameAudio || externalAudio);
    std::optional<std::filesystem::path> stagedVideoPath;
    if (stageVideo) {
        std::error_code ec;
        auto const      stageDirectory = reserveVideoStage(outputDirectory, ec);
        if (ec) return rejectStart(ExportError::WriteFailed, "Cannot reserve video stage: " + ec.message());
        stagedVideoPath = stageDirectory / std::format("video{}", containerExtension(settings.container));
    }
    if (!mCoordinator.start(std::move(settings), project, stagedVideoPath)) {
        if (stagedVideoPath) discardVideoStage(mHost.context(), *stagedVideoPath, outputDirectory, false);
        mPhase = Phase::Faulted;
        return false;
    }

    mStagedVideoOwned = false;
    mPlan             = mCoordinator.plan();
    if (!mPlan) {
        if (stagedVideoPath) discardVideoStage(mHost.context(), *stagedVideoPath, outputDirectory, false);
        failExport(ExportError::InvalidSettings, "The export plan was not retained by the coordinator");
        return false;
    }
    mGameAudioCaptureRequested = mPlan->settings.audio;
    if (mGameAudioCaptureRequested && !beginAudioCapture()) return false;
    mExportAudioTracks.clear();
    if (externalAudio) {
        mExportAudioTracks = project.audioTracks;
        trimExternalAudioToPlan(mExportAudioTracks, *mPlan, project);
    }

    bool const previousPaused = mReplay.isPaused();
    if (!mReplay.setPaused(true)) {
        failExport(ExportError::ReplayUnavailable, "Unable to pause the replay for export");
        return false;
    }
    mPreviousPaused = previousPaused;

    if (!mBoundary.open(ExportCaptureCapacity, mPlan->settings, project, std::move(cameraFallback))) {
        auto const boundaryStatus = mBoundary.status();
        failExport(
            ExportError::CaptureUnavailable,
            boundaryStatus.executor.message.empty() ? "The offline renderer could not be opened"
                                                    : boundaryStatus.executor.message
        );
        return false;
    }
    mReadyFrames.clear();
    mNextFrameIndex = 0;
    mWaitMicros.fill(0);
    mWaitHits.fill(0);
    mWaitChargedAt = {};
    mWaitCharged.reset();
    mClientUpdates     = 0;
    mAtFrameBoundary = true;
    mParked          = false;
    (void)mBoundary.takePacing();
    updateExportActivity(true, mReplay);
    mPhase     = Phase::Rendering;
    mStartedAt = std::chrono::steady_clock::now();
    mPauseClock.reset(mStartedAt);
    mStartedEncoderName  = resolvedEncoder(mPlan->settings);
    auto const& planned  = mPlan->settings;
    std::string audioLog = "false";
    if (planned.audio) {
        std::string const channels = std::to_string(planned.audioStereo ? 2 : 1) + " ch";
        audioLog                   = planned.format == ExportFormat::Mp4Video && containerMuxesAudio(planned.container)
                                       ? "true (" + channels + ", " + std::string(ffmpegAudioEncoder(planned.audioCodec)) + " "
                           + std::to_string(planned.audioBitrateKbps) + "k)"
                                       : "sidecar wav (" + channels + ")";
    }
    log::info(
        mHost.context(),
        "Video export started: output={}, frames={}, ticks={}-{}, fps={}/{}, resolution={}x{}, ssaa={}, "
        "warmup={}, extraRenders={}, container={} codec={} backend={} encoder={} quality={} preset={} crf={}, "
        "hideHud={}, "
        "audio={}",
        core::util::pathToUtf8(mCoordinator.status().outputPath),
        mPlan->frameCount,
        mPlan->settings.startTick,
        mPlan->settings.endTick,
        mPlan->settings.frameRate.numerator,
        mPlan->settings.frameRate.denominator,
        mPlan->settings.resolutionX,
        mPlan->settings.resolutionY,
        mPlan->settings.ssaa,
        mPlan->settings.warmupFrames,
        mPlan->settings.extraRenders,
        containerName(mPlan->settings.container),
        videoCodecName(mPlan->settings.videoCodec),
        backendName(mPlan->settings.encoder),
        resolvedEncoder(mPlan->settings),
        qualityName(mPlan->settings.quality),
        x264Preset(mPlan->settings.encodeSpeed),
        mPlan->settings.videoCrf ? std::to_string(*mPlan->settings.videoCrf) : std::string("-"),
        mPlan->settings.hideHud,
        audioLog
    );
    return true;
}

bool ExportSession::finalizeAudio() {
    if (!mPlan) {
        failExport(ExportError::InvalidSettings, "The export plan was lost before audio finalization");
        return false;
    }

    // finish() has already disarmed capture. Validate this job's result before mixing any external tracks.
    if (mGameAudioCaptureRequested) {
        auto const* receipt = mJob && mJob->receipt ? &*mJob->receipt : nullptr;
        if (!mJob || mJob->failed || !receipt || receipt->outcome != game::TaskOutcome::Executed
            || receipt->error.code != game::ErrorCode::None || !receipt->framesDelivered) {
            log::warn(
                mHost.context(),
                "Game audio capture failed: hasJob={}, failed={}, invalid={}, observedRate={}, observedChannels={}, "
                "hasReceipt={}, outcome={}, errorCode={}, errorReason={}, framesDelivered={}, queuedFrames={}, "
                "wavFinalizeOk={}, ticketMatch={}",
                bool(mJob),
                mJob && mJob->failed,
                mJob && mJob->invalid,
                mJob ? mJob->observedSampleRate : 0,
                mJob ? mJob->observedChannels : 0,
                receipt != nullptr,
                receipt ? static_cast<int>(receipt->outcome) : -1,
                receipt ? static_cast<int>(receipt->error.code) : -1,
                receipt ? receipt->error.reason : "-",
                receipt ? receipt->framesDelivered : 0,
                mJob ? mJob->queuedFrames : 0,
                mJob && mJob->wavFinalizeOk,
                mJob && mJob->ticketMatch
            );
            failExport(ExportError::CaptureUnavailable, "Game audio capture failed or produced no audio");
            return false;
        }
        if (auto error = audioWavError(mTemporaryAudioCapture, *mPlan); !error.empty()) {
            failExport(ExportError::CaptureUnavailable, "Invalid game audio WAV: " + error);
            return false;
        }
    }
    // An entirely trimmed track still needs the silent mix promised when the stage was reserved.
    bool const hasExternalAudio = !mExportAudioTracks.empty();

    if (!mGameAudioCaptureRequested && !hasExternalAudio) {
        if (!isVideoStage(mPlan->outputPath, mPlan->settings.outputDirectory)) return true;
        failExport(ExportError::CaptureUnavailable, "The staged video has no audio to publish");
        return false;
    }
    if (hasExternalAudio) {
        std::string error;
        auto        scratch = reserveUniqueScratchPath(mPlan->outputPath, "mix", ".wav", &error);
        if (!scratch) {
            failExport(ExportError::CaptureUnavailable, std::move(error));
            return false;
        }
        mTemporaryAudioMix = std::move(*scratch);
        if (!audio::external::mixExternalAudioForExport(
                *mPlan,
                mExportAudioTracks,
                mTemporaryAudioCapture,
                mTemporaryAudioMix
            )) {
            failExport(ExportError::CaptureUnavailable, "Unable to mix external audio for this export");
            return false;
        }
        if (auto mixError = audioWavError(mTemporaryAudioMix, *mPlan); !mixError.empty()) {
            failExport(ExportError::CaptureUnavailable, "Invalid mixed audio WAV: " + mixError);
            return false;
        }
    }

    auto&       wav      = hasExternalAudio ? mTemporaryAudioMix : mTemporaryAudioCapture;
    auto const& settings = mPlan->settings;
    if (settings.format == ExportFormat::Mp4Video && containerMuxesAudio(settings.container)) {
        auto const finalPath = mCoordinator.status().outputPath;
        if (!mStagedVideoOwned
            || !audio::exportmux::muxAudioIntoVideo(
                mPlan->outputPath,
                wav,
                settings.container,
                settings.audioCodec,
                settings.audioBitrateKbps
            )) {
            failExport(ExportError::CaptureUnavailable, "Unable to mux export audio into the video");
            return false;
        }
        std::error_code ec;
        if (!regularFileBytes(mPlan->outputPath)) {
            failExport(ExportError::WriteFailed, "The muxed video is missing or empty");
            return false;
        }
        if (!io::moveFileNoReplace(mPlan->outputPath, finalPath, ec)) {
            failExport(ExportError::WriteFailed, "Unable to publish the muxed video: " + ec.message());
            return false;
        }
        // Publication consumed the stage file; a new occupant of that path is not ours.
        mStagedVideoOwned          = false;
        auto const stagedVideoPath = std::exchange(mPlan->outputPath, finalPath);
        discardAudioScratch();
        discardVideoStage(mHost.context(), stagedVideoPath, settings.outputDirectory, false);
        return true;
    } else {
        // Publish only validated audio. Never replace an existing sidecar (it may itself be an input clip).
        auto sidecar = mPlan->outputPath;
        if (settings.format == ExportFormat::Mp4Video) sidecar.replace_extension();
        sidecar += mGameAudioCaptureRequested ? ".audio.wav" : ".wav";
        std::error_code ec;
        if (!io::moveFileNoReplace(wav, sidecar, ec)) {
            failExport(ExportError::WriteFailed, "Unable to publish the export audio WAV: " + ec.message());
            return false;
        }
        wav.clear(); // Publication consumed this reservation; the scratch name can already be reused.
        log::info(mHost.context(), "Export audio written to {}", core::util::pathToUtf8(sidecar));
    }
    discardAudioScratch();
    return true;
}

bool ExportSession::captureWriterCompletion() {
    if (!mCoordinator.isWriterReadyForCompletionAck()) return false;
    mStagedVideoOwned = mPlan && isVideoStage(mPlan->outputPath, mPlan->settings.outputDirectory);
    return true;
}

void ExportSession::onClientUpdate(game::ClientUpdateSample const&) try {
    if (mPhase != Phase::Rendering && mPhase != Phase::Draining) {
        auto cleanup = pollCleanup();
        if (auto error = game::errorOf(cleanup)) {
            if (error->code != game::ErrorCode::Busy && mPhase == Phase::Finalizing)
                failExport(ExportError::CaptureFailed, error->reason);
            return;
        }
    }
    if (!isExportActive()) return;
    ++mClientUpdates;
    auto const coordinatorStatus = mCoordinator.status();
    if (mPhase == Phase::Finalizing || mPhase == Phase::Cancelling) {
        if (mPhase == Phase::Finalizing && captureWriterCompletion()) {
            // Measured before the audio mux, which does not scale with the rendered pixels.
            if (mPlan) {
                // Parked time is left out so pauses do not skew the throughput the estimate learns from.
                std::chrono::duration<double> const elapsed =
                    mPauseClock.activeElapsed(std::chrono::steady_clock::now());
                recordExportThroughput(exportWorkPixels(mPlan->settings, mPlan->frameCount), elapsed.count());
                // Before the audio mux, so the file holds only the video stream the estimate's video part predicts.
                auto const videoBytes = measureExportedVideoBytes(*mPlan);
                if (!videoBytes) {
                    failExport(ExportError::WriteFailed, "Export writer output is missing, empty or incomplete");
                    return;
                }
                recordExportSize(
                    sizeCorrectionKey(mPlan->settings),
                    videoBytes,
                    estimateVideoMidpointBytes(mPlan->settings, mPlan->frameCount, mStartedEncoderName)
                );
            }
            // The writer has closed its output; audio jobs still need to publish the final video or sidecar.
            if (!finalizeAudio()) return;
            auto const finalBytes = mPlan ? measureExportedVideoBytes(*mPlan) : 0;
            if (!finalBytes) {
                failExport(ExportError::WriteFailed, "Final export output is missing, empty or incomplete");
                return;
            }
            if (!mCoordinator.acknowledgeCompletion(finalBytes, mPlan->outputPath)) return;
            auto const finalElapsed =
                std::chrono::duration<double>(mPauseClock.activeElapsed(std::chrono::steady_clock::now())).count();
            mExportAudioTracks.clear();
            (void)pollCleanup();
            updateExportActivity(false, mReplay);
            mPhase = Phase::Completed;
            log::info(
                mHost.context(),
                "Video export completed: {} frames written to {} ({} bytes in {:.2f}s)",
                mNextFrameIndex,
                mPlan ? core::util::pathToUtf8(mPlan->outputPath) : std::string{},
                finalBytes,
                finalElapsed
            );
        } else if (coordinatorStatus.state == ExportState::Cancelled) {
            mExportAudioTracks.clear();
            (void)pollCleanup();
            discardAudioScratch();
            updateExportActivity(false, mReplay);
            mPhase = Phase::Cancelled;
        } else if (coordinatorStatus.state == ExportState::Faulted) {
            mExportAudioTracks.clear();
            (void)pollCleanup();
            discardAudioScratch();
            updateExportActivity(false, mReplay);
            mPhase = Phase::Faulted;
        }
        return;
    }
    if (!mPlan) {
        failExport(ExportError::CaptureUnavailable, "The offline render boundary is no longer available");
        return;
    }
    if (coordinatorStatus.state == ExportState::Faulted) {
        closeCapture(true);
        (void)pollCleanup();
        discardAudioScratch();
        updateExportActivity(false, mReplay);
        mPhase = Phase::Faulted;
        return;
    }
    if (coordinatorStatus.state == ExportState::Cancelled) {
        closeCapture(true);
        (void)pollCleanup();
        discardAudioScratch();
        updateExportActivity(false, mReplay);
        mPhase = Phase::Cancelled;
        return;
    }

    auto const boundaryStatus = mBoundary.status();
    if (boundaryStatus.state == OfflineRenderBoundaryState::Faulted) {
        failExport(
            mapBoundaryError(boundaryStatus.error),
            boundaryStatus.message.empty() ? "The offline renderer failed" : boundaryStatus.message
        );
        return;
    }

    // Parked: nothing is submitted and the boundary is not advanced, so neither the replay nor the client tick moves.
    if (mPhase == Phase::Rendering && parkIfPaused(coordinatorStatus.state)) return;

    auto const submission = collectDownloads();
    if (submission == SubmissionResult::Failed || submission == SubmissionResult::Backpressured) {
        waitFor(
            submission == SubmissionResult::Backpressured ? OfflineRenderWaitReason::WriterBackpressure
                                                          : OfflineRenderWaitReason::Failed
        );
        return;
    }

    if (mPhase == Phase::Draining) {
        waitFor(OfflineRenderWaitReason::Draining);
        if (mReadyFrames.empty() && mBoundary.isDrained()) finish();
        return;
    }

    while (mPhase == Phase::Rendering) {
        auto frame = mPlan->frame(mNextFrameIndex);
        if (!frame) {
            failExport(ExportError::InvalidTimeline, "The export frame plan ended unexpectedly");
            return;
        }

        mAtFrameBoundary = false;
        switch (mBoundary.advance(*frame)) {
        case OfflineRenderStepResult::Waiting:
        case OfflineRenderStepResult::Backpressured:
            waitFor(mBoundary.lastWaitReason());
            return;
        case OfflineRenderStepResult::Failed: {
            auto const status = mBoundary.status();
            failExport(
                mapBoundaryError(status.error),
                status.message.empty() ? "The offline renderer failed" : status.message
            );
            return;
        }
        case OfflineRenderStepResult::FrameSubmitted:
            accumulateWait(std::chrono::steady_clock::now());
            mWaitCharged = OfflineRenderWaitReason::None;
            ++mWaitHits[static_cast<size_t>(OfflineRenderWaitReason::None)];
            ++mNextFrameIndex;
            mAtFrameBoundary = true;
            if (mNextFrameIndex >= mPlan->frameCount) {
                if (!mBoundary.beginDrain()) {
                    failExport(ExportError::CaptureFailed, "The offline renderer could not enter its drain phase");
                    return;
                }
                mPhase = Phase::Draining;
                // Every frame is captured, so a pause that arrived during the last one has nothing left to hold.
                if (mCoordinator.status().state == ExportState::Paused) (void)mCoordinator.resume();
            } else if (parkIfPaused(mCoordinator.status().state)) {
                return;
            }
            break;
        }
    }
} catch (...) {
    closeCapture(true);
    (void)pollCleanup();
    throw;
}

void ExportSession::cancelExport() {
    if (!isExportActive() && mPhase != Phase::Faulted) return;
    if (mPhase == Phase::Cancelling) return;
    bool const preserveFailure = mPhase == Phase::Faulted || mCoordinator.status().state == ExportState::Faulted;
    log::info(mHost.context(), "Video export cancelled after {} frames", mNextFrameIndex);
    closeCapture(true);
    mCoordinator.cancel();
    (void)pollCleanup();
    discardAudioScratch();
    mStartedEncoderName.clear();
    if (!preserveFailure) {
        mPhase = Phase::Cancelling;
    } else {
        updateExportActivity(false, mReplay);
    }
}

bool ExportSession::pauseExport() {
    if (mPhase != Phase::Rendering) return false;
    return mCoordinator.pause();
}

bool ExportSession::resumeExport() {
    // The frame loop unparks on its next tick.
    return mPhase == Phase::Rendering && mCoordinator.resume();
}

void ExportSession::resetExport() {
    if (isExportActive() || mPhase == Phase::Faulted) cancelExport();
    closeCapture(true);
    mStagedVideoOwned = mCoordinator.reset() || mStagedVideoOwned;
    updateExportActivity(false, mReplay);
    discardAudioScratch();
    mPlan.reset();
    mStagedVideoOwned          = false;
    mGameAudioCaptureRequested = false;
    mExportAudioTracks.clear();
    mStartedEncoderName.clear();
    mReadyFrames.clear();
    mNextFrameIndex  = 0;
    mAtFrameBoundary = true;
    mParked          = false;
    mPhase           = Phase::Idle;
}

bool ExportSession::parkIfPaused(ExportState state) {
    auto const now = std::chrono::steady_clock::now();
    if (state == ExportState::Paused && mAtFrameBoundary) {
        if (!mParked) {
            // Paused time is charged to no wait reason, so the wait profile only covers the export's own work.
            accumulateWait(now);
            mWaitCharged.reset();
            mParked = true;
            mPauseClock.setPaused(true, now);
            log::info(mHost.context(), "Video export paused before frame {}", mNextFrameIndex);
        }
        return true;
    }
    if (mParked) {
        mParked        = false;
        mWaitChargedAt = now;
        mPauseClock.setPaused(false, now);
        log::info(mHost.context(), "Video export resumed at frame {}", mNextFrameIndex);
    }
    return false;
}

bool ExportSession::isVideoExportAvailable() const {
    if (mStopping) return false;
    auto const bits = mHost.clientSession().capabilityBits();
    return bits.has(game::CapBit::OfflineRender) && bits.has(game::CapBit::FrameCapture)
        && bits.has(game::CapBit::ExportClock);
}

bool ExportSession::isExportActive() const {
    return mPhase == Phase::Rendering || mPhase == Phase::Draining || mPhase == Phase::Finalizing
        || mPhase == Phase::Cancelling;
}

ExportSession::SubmissionResult ExportSession::submitReadyFrames() {
    while (!mReadyFrames.empty()) {
        auto const result = mCoordinator.trySubmit(mReadyFrames.front());
        if (result == FrameWriterSubmitResult::Backpressured) return SubmissionResult::Backpressured;
        if (result != FrameWriterSubmitResult::Accepted) {
            failExport(ExportError::WriteFailed, "The export frame writer rejected a captured frame");
            return SubmissionResult::Failed;
        }
        mReadyFrames.pop_front();
    }
    return SubmissionResult::Ready;
}

ExportSession::SubmissionResult ExportSession::collectDownloads() {
    auto const submission = submitReadyFrames();
    if (submission == SubmissionResult::Failed) return submission;

    // Draining even while backpressured is what keeps the boundary from re-rendering its armed sample forever.
    while (mReadyFrames.size() < ExportCaptureCapacity) {
        auto frame = mBoundary.finishDownload();
        if (!frame) break;
        mReadyFrames.emplace_back(std::move(*frame));
    }
    return submitReadyFrames();
}

void ExportSession::waitFor(OfflineRenderWaitReason reason) {
    accumulateWait(std::chrono::steady_clock::now());
    mWaitCharged = reason;
    ++mWaitHits[static_cast<size_t>(reason)];
}

void ExportSession::reportWaitProfile() const {
    if (mClientUpdates == 0) return;
    static constexpr std::array<char const*, WaitReasonCount> names{
        "None",
        "WriterBackpressure",
        "CaptureCapacity",
        "ReplayPreparation",
        "DimensionTransition",
        "UiStable",
        "NativeTick",
        "WarmupCpu",
        "WarmupBudget",
        "WarmupUi",
        "CaptureArm",
        "CpuSample",
        "CapturePending",
        "CollectPending",
        "Draining",
        "Failed",
        "ExtraRender",
        "Unknown",
    };
    uint64_t total = 0;
    for (auto const micros : mWaitMicros) total += micros;
    auto const frames = std::max<uint64_t>(mNextFrameIndex, 1);

    std::string breakdown;
    for (size_t index = 0; index < WaitReasonCount; ++index) {
        if (mWaitMicros[index] == 0 && mWaitHits[index] == 0) continue;
        if (!breakdown.empty()) breakdown += ", ";
        breakdown += std::format(
            "{}={:.1f}ms ({:.2f}/frame, {} hits)",
            names[index],
            static_cast<double>(mWaitMicros[index]) / 1000.0,
            static_cast<double>(mWaitMicros[index]) / 1000.0 / static_cast<double>(frames),
            mWaitHits[index]
        );
    }
    log::debug(
        mHost.context(),
        "Export wait profile: frames={}, clientUpdates={} ({:.2f}/frame), totalMs={:.0f} ({:.2f}/frame); {}",
        mNextFrameIndex,
        mClientUpdates,
        static_cast<double>(mClientUpdates) / static_cast<double>(frames),
        static_cast<double>(total) / 1000.0,
        static_cast<double>(total) / 1000.0 / static_cast<double>(frames),
        breakdown
    );
}

void ExportSession::accumulateWait(std::chrono::steady_clock::time_point now) {
    if (mWaitCharged && mWaitChargedAt != std::chrono::steady_clock::time_point{}) {
        mWaitMicros[static_cast<size_t>(*mWaitCharged)] +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - mWaitChargedAt).count());
    }
    mWaitChargedAt = now;
}

ExportError ExportSession::mapBoundaryError(OfflineRenderBoundaryError error) const {
    switch (error) {
    case OfflineRenderBoundaryError::ReplayUnavailable:
    case OfflineRenderBoundaryError::ReplayFailed:
        return ExportError::ReplayUnavailable;
    case OfflineRenderBoundaryError::TickUnavailable:
    case OfflineRenderBoundaryError::ClockUnavailable:
    case OfflineRenderBoundaryError::CaptureUnavailable:
        return ExportError::CaptureUnavailable;
    case OfflineRenderBoundaryError::InvalidFrame:
        return ExportError::InvalidFrame;
    case OfflineRenderBoundaryError::None:
    case OfflineRenderBoundaryError::CaptureFailed:
    case OfflineRenderBoundaryError::InvalidState:
        return ExportError::CaptureFailed;
    }
    return ExportError::CaptureFailed;
}

void ExportSession::finish() {
    closeCapture(false);
    if (!mCoordinator.finish()) {
        auto const status = mCoordinator.status();
        (void)pollCleanup();
        discardAudioScratch();
        if (status.state == ExportState::Cancelling) {
            mPhase = Phase::Cancelling;
        } else {
            updateExportActivity(false, mReplay);
            mPhase = Phase::Faulted;
        }
        return;
    }
    (void)pollCleanup();
    mPhase = Phase::Finalizing;
}

void ExportSession::failExport(ExportError error, std::string message) {
    if (!isExportActive() && !exporting::isExportActive(mCoordinator.status().state)) {
        mCoordinator.fail(error, std::move(message));
        mPhase = Phase::Faulted;
        return;
    }
    log::error(mHost.context(), "Video export failed at frame {}: {}", mNextFrameIndex, message);
    // Audio can reject a job before the replay or renderer has been touched, or after both were restored.
    if (mPreviousPaused) closeCapture(true);
    bool const awaitingAck = mPhase == Phase::Finalizing && mCoordinator.isWriterReadyForCompletionAck();
    if (awaitingAck) mCoordinator.failCompletion(error, std::move(message));
    else mCoordinator.fail(error, std::move(message));
    (void)pollCleanup();
    discardAudioScratch();
    // The writer has already completed when audio finalization fails; there is no cancellation left to poll.
    if (awaitingAck) {
        mExportAudioTracks.clear();
        updateExportActivity(false, mReplay);
        mPhase = Phase::Faulted;
        return;
    }
    mPhase = Phase::Cancelling;
}

void ExportSession::discardAudioScratch() {
    if (mJob) (void)mJob->wav.finalize();
    if (!mAudio) mJob.reset();
    // Only reservations made by this job are ours. A failed capture can report an unrelated or stale path.
    for (auto* scratch : {&mTemporaryAudioCapture, &mTemporaryAudioMix}) {
        if (scratch->empty()) continue;
        std::error_code ec;
        std::filesystem::remove(*scratch, ec);
        if (ec) {
            log::warn(
                mHost.context(),
                "Unable to remove export audio scratch {}: {}",
                core::util::pathToUtf8(*scratch),
                ec.message()
            );
        }
        scratch->clear();
    }
    // During cancellation the writer may still hold the video. The terminal tick or reset retries after it closes.
    if (mPlan && isVideoStage(mPlan->outputPath, mPlan->settings.outputDirectory)
        && mCoordinator.status().state != ExportState::Cancelling) {
        // The writer can publish after cancellation starts, without ever becoming ready for acknowledgement.
        bool const owned = std::exchange(mStagedVideoOwned, false) || mCoordinator.hasWriterPublishedOutput();
        discardVideoStage(mHost.context(), mPlan->outputPath, mPlan->settings.outputDirectory, owned);
        mPlan->outputPath.clear();
    }
}

void ExportSession::restoreReplayState() {
    if (!mPreviousPaused) return;
    bool const previousPaused = *mPreviousPaused;
    mPreviousPaused.reset();
    if (mReplay.isActive()) {
        (void)mReplay.setPaused(previousPaused);
        mReplay.publishCompatSnapshot();
    }
}

void ExportSession::closeCapture(bool cancelled) {
    reportWaitProfile();
    {
        auto const pacing = mBoundary.takePacing();
        if (pacing.requests != 0) {
            double const claims = static_cast<double>(std::max<uint64_t>(pacing.claims, 1));
            log::debug(
                mHost.context(),
                "Export native tick pacing: requests={}, claims={}, claimWait avg={:.2f}ms max={:.2f}ms",
                pacing.requests,
                pacing.claims,
                static_cast<double>(pacing.claimLatencyMicros) / 1000.0 / claims,
                static_cast<double>(pacing.maxClaimLatencyMicros) / 1000.0
            );
        }
    }
    setOfflineRenderActivityActive(false);
    if (cancelled) mBoundary.cancel();
    else mBoundary.close();
    mReadyFrames.clear();
}


game::Status ExportSession::pollCleanup() {
    auto binding = mBoundary.pollClose();
    // The replay timeline holds pause until the last render callback has retired.
    if (game::isOk(binding)) restoreReplayState();
    if (mAudio) {
        auto stop = audio::exportcap::stopCapture(mHost, *mAudio);
        if (!game::isOk(stop)) return stop;
        auto drain = mHost.audio().drainReceipts();
        if (!game::isOk(drain)) return drain;
        mJob->wavFinalizeOk = mJob->wav.finalize();
        mJob->ticketMatch   = mJob->receipt && mJob->receipt->ticket == *mAudio;
        if (!mJob->wavFinalizeOk || !mJob->ticketMatch || mJob->invalid) mJob->failed = true;
        mAudio.reset();
    }
    return binding;
}

game::Status ExportSession::shutdown() {
    if (mStopped) return game::okStatus();
    if (!std::exchange(mStopping, true)) cancelExport();
    auto result = pollCleanup();
    if (!game::isOk(result)) return result;
    auto gain = mHost.audio().setMasterGain(std::nullopt);
    if (!game::isOk(gain)) return gain;
    resetExport();
    mStopped = true;
    return game::okStatus();
}

} // namespace playback::exporting

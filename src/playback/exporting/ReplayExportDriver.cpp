#include "ReplayExportDriver.h"

#include "ExportActivity.h"

#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/core/exporting/ExportAudioLedger.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/TransparentBackground.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <algorithm>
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

void updateExportActivity(
    bool                             active,
    ports::IReplaySession const&     replay,
    std::function<void(bool)> const& applyEcoMode
) {
    // applyExportEcoMode(false) returns immediately unless Eco Mode is suspended, so a second end is harmless.
    if (setExportActivityActive(active) && applyEcoMode) applyEcoMode(active);
    if (replay.isActive()) replay.publishCompatSnapshot();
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
    if (ec) ports::logWarn("Unable to remove private video stage: {}", ec.message());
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

ReplayExportDriver::ReplayExportDriver(
    ExportCoordinator&       coordinator,
    ports::IReplaySession&   replay,
    ExportDriverPlatformPort platform,
    ExportKeyframePorts      keyframePorts
)
: mCoordinator(coordinator),
  mReplay(replay),
  mPlatform(std::move(platform)),
  mKeyframePorts(std::move(keyframePorts)) {
    mCoordinator.setDeferCompletionAck(true);
}

ReplayExportDriver::~ReplayExportDriver() { reset(); }

void ReplayExportDriver::setRendererAvailable(bool available) {
    if (mRenderBoundary && isActive()) cancel();
    mRenderBoundary.reset();
    if (available && mPlatform.makeRenderBoundary && mKeyframePorts.session) {
        mRenderBoundary = mPlatform.makeRenderBoundary(*mKeyframePorts.session);
        if (mRenderBoundary) mRenderBoundary->setKeyframePorts(mKeyframePorts);
    }
}

bool ReplayExportDriver::acquireExportTimingLease() {
    if (mClockLeaseAcquired || mThrottlingLeaseAcquired) return true;

    auto const& installed = mPlatform.isOfflineRenderClockInstalled;
    if (!installed || !installed()) {
        if (!mPlatform.hookOfflineRenderClock) return false;
        // Even a failed install may leave a partial hook that needs rollback.
        mClockLeaseAcquired = true;
        if (!mPlatform.hookOfflineRenderClock(true)) {
            releaseExportTimingLease();
            return false;
        }
    }
    // A successful hook request does not guarantee that the clock is ready.
    if (installed && !installed()) {
        releaseExportTimingLease();
        return false;
    }
    if (mPlatform.setExportThrottlingDisabled) {
        mPlatform.setExportThrottlingDisabled(true);
        mThrottlingLeaseAcquired = true;
    }
    return true;
}

void ReplayExportDriver::releaseExportTimingLease() {
    if (std::exchange(mThrottlingLeaseAcquired, false)) mPlatform.setExportThrottlingDisabled(false);
    if (std::exchange(mClockLeaseAcquired, false) && !mPlatform.hookOfflineRenderClock(false)) {
        ports::logError("Unable to remove export-scoped offline render hooks");
    }
}

bool ReplayExportDriver::isGameAudioCaptureAvailable() const {
    return mPlatform.exportBegin && mPlatform.exportEnd && mPlatform.finalizeSidecar && mPlatform.captureOutcome
        && mPlatform.isGameAudioCaptureAvailable && mPlatform.isGameAudioCaptureAvailable();
}

bool ReplayExportDriver::beginAudioCapture() {
    if (!isGameAudioCaptureAvailable()) {
        fail(ExportError::CaptureUnavailable, "Game audio capture is unavailable for this export");
        return false;
    }

    // Request a standalone WAV even for a video. The driver owns the reservation and does the mux after validation.
    auto captureSettings            = mPlan->settings;
    captureSettings.outputDirectory = mPlan->outputPath.parent_path();
    captureSettings.format          = ExportFormat::PngSequence;
    captureSettings.container       = ExportContainer::PngSequence;
    std::error_code ec;
    std::filesystem::create_directories(captureSettings.outputDirectory, ec);
    if (ec) {
        fail(ExportError::CaptureUnavailable, "Cannot create the audio capture directory: " + ec.message());
        return false;
    }
    // Use a short stem so audioCaptureFileName never truncates the unique part of the reserved name.
    constexpr std::string_view suffix = ".audio.wav";
    std::string                error;
    auto scratch = reserveUniqueScratchPath(captureSettings.outputDirectory / "playback", "capture", suffix, &error);
    if (!scratch) {
        fail(ExportError::CaptureUnavailable, std::move(error));
        return false;
    }
    mTemporaryAudioCapture     = std::move(*scratch);
    captureSettings.outputName = core::util::pathToUtf8(mTemporaryAudioCapture.filename());
    captureSettings.outputName.resize(captureSettings.outputName.size() - suffix.size());
    if (captureSettings.outputDirectory / utf8Path(audioCaptureFileName(captureSettings)) != mTemporaryAudioCapture) {
        fail(ExportError::CaptureUnavailable, "The audio capture path does not match its reservation");
        return false;
    }
    // Detach preview gain while FMOD still runs in real time, before capture gates updates.
    if (auto* stage = ports::tryGameAudioGainStage()) (void)stage->reset();
    auto result = mPlatform.exportBegin(captureSettings);
    if (!result.ok) {
        fail(
            ExportError::CaptureUnavailable,
            result.errorMessage.empty() ? "Unable to start game audio capture" : std::move(result.errorMessage)
        );
        return false;
    }
    mGameAudioCaptureArmed = true;
    return true;
}

bool ReplayExportDriver::start(
    ExportSettings                               settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::string>                   cameraFallback
) {
    if (isActive()) return false;
    mGameAudioCaptureRequested = false;
    discardAudioScratch();
    if (!mPlatform.isIdleDetectionGuardInstalled || !mPlatform.isIdleDetectionGuardInstalled()) {
        mCoordinator.fail(
            ExportError::CaptureUnavailable,
            "Minecraft's idle detection guard is unavailable; export was blocked to prevent invalid frames"
        );
        mPhase = Phase::Faulted;
        return false;
    }
    if ((mPlatform.isOfflineRenderClockAvailable && !mPlatform.isOfflineRenderClockAvailable())
        || !acquireExportTimingLease()) {
        mCoordinator.fail(
            ExportError::CaptureUnavailable,
            "The offline render clock could not be installed for this export"
        );
        mPhase = Phase::Faulted;
        return false;
    }
    auto const rejectStart = [this](ExportError error, std::string message) {
        releaseExportTimingLease();
        mCoordinator.fail(error, std::move(message));
        mPhase = Phase::Faulted;
        return false;
    };
    if (!mRenderBoundary) {
        return rejectStart(ExportError::CaptureUnavailable, "The offline renderer boundary is unavailable");
    }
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
        if (stagedVideoPath) discardVideoStage(*stagedVideoPath, outputDirectory, false);
        releaseExportTimingLease();
        mPhase = Phase::Faulted;
        return false;
    }

    mStagedVideoOwned = false;
    mPlan             = mCoordinator.plan();
    if (!mPlan) {
        if (stagedVideoPath) discardVideoStage(*stagedVideoPath, outputDirectory, false);
        fail(ExportError::InvalidSettings, "The export plan was not retained by the coordinator");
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
        fail(ExportError::ReplayUnavailable, "Unable to pause the replay for export");
        return false;
    }
    mPreviousPaused = previousPaused;
    visuals::setHudHiddenForExport(mPlan->settings.hideHud);

    if (!mRenderBoundary->open(ExportCaptureCapacity, mPlan->settings, project, std::move(cameraFallback))) {
        auto const boundaryStatus = mRenderBoundary->status();
        fail(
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
    mDriverTicks     = 0;
    mAtFrameBoundary = true;
    mParked          = false;
    if (mPlatform.takeOfflineReplayTickPacing) (void)mPlatform.takeOfflineReplayTickPacing();
    updateExportActivity(true, mReplay, mPlatform.applyExportEcoMode);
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
    ports::logInfo(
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

bool ReplayExportDriver::finalizeAudio() {
    if (!mPlan) {
        fail(ExportError::InvalidSettings, "The export plan was lost before audio finalization");
        return false;
    }

    // finish() has already disarmed capture. Validate this job's result before mixing any external tracks.
    if (mGameAudioCaptureRequested) {
        mPlatform.finalizeSidecar();
        auto outcome = mPlatform.captureOutcome();
        if (!outcome.ok || outcome.sidecarPath != mTemporaryAudioCapture) {
            fail(
                ExportError::CaptureUnavailable,
                outcome.errorMessage.empty() ? "Game audio capture failed or produced no audio"
                                             : std::move(outcome.errorMessage)
            );
            return false;
        }
        if (auto error = audioWavError(mTemporaryAudioCapture, *mPlan); !error.empty()) {
            fail(ExportError::CaptureUnavailable, "Invalid game audio WAV: " + error);
            return false;
        }
    }
    // An entirely trimmed track still needs the silent mix promised when the stage was reserved.
    bool const hasExternalAudio = !mExportAudioTracks.empty();

    if (!mGameAudioCaptureRequested && !hasExternalAudio) {
        if (!isVideoStage(mPlan->outputPath, mPlan->settings.outputDirectory)) return true;
        fail(ExportError::CaptureUnavailable, "The staged video has no audio to publish");
        return false;
    }
    if (hasExternalAudio) {
        std::string error;
        auto        scratch = reserveUniqueScratchPath(mPlan->outputPath, "mix", ".wav", &error);
        if (!scratch) {
            fail(ExportError::CaptureUnavailable, std::move(error));
            return false;
        }
        mTemporaryAudioMix = std::move(*scratch);
        if (!mPlatform.mixExternalAudioForExport
            || !mPlatform.mixExternalAudioForExport(
                *mPlan,
                mExportAudioTracks,
                mTemporaryAudioCapture,
                mTemporaryAudioMix
            )) {
            fail(ExportError::CaptureUnavailable, "Unable to mix external audio for this export");
            return false;
        }
        if (auto mixError = audioWavError(mTemporaryAudioMix, *mPlan); !mixError.empty()) {
            fail(ExportError::CaptureUnavailable, "Invalid mixed audio WAV: " + mixError);
            return false;
        }
    }

    auto&       wav      = hasExternalAudio ? mTemporaryAudioMix : mTemporaryAudioCapture;
    auto const& settings = mPlan->settings;
    if (settings.format == ExportFormat::Mp4Video && containerMuxesAudio(settings.container)) {
        auto const finalPath = mCoordinator.status().outputPath;
        // The injected mux port operates in place, exclusively on the private stage.
        if (!mStagedVideoOwned || !mPlatform.muxAudioIntoVideo
            || !mPlatform.muxAudioIntoVideo(
                mPlan->outputPath,
                wav,
                settings.container,
                settings.audioCodec,
                settings.audioBitrateKbps
            )) {
            fail(ExportError::CaptureUnavailable, "Unable to mux export audio into the video");
            return false;
        }
        std::error_code ec;
        if (!regularFileBytes(mPlan->outputPath)) {
            fail(ExportError::WriteFailed, "The muxed video is missing or empty");
            return false;
        }
        if (!audio::exportmux::publishNewOutput(mPlan->outputPath, finalPath, ec)) {
            fail(ExportError::WriteFailed, "Unable to publish the muxed video: " + ec.message());
            return false;
        }
        // Publication consumed the stage file; a new occupant of that path is not ours.
        mStagedVideoOwned          = false;
        auto const stagedVideoPath = std::exchange(mPlan->outputPath, finalPath);
        discardAudioScratch();
        discardVideoStage(stagedVideoPath, settings.outputDirectory, false);
        return true;
    } else {
        // Publish only validated audio. Never replace an existing sidecar (it may itself be an input clip).
        auto sidecar = mPlan->outputPath;
        if (settings.format == ExportFormat::Mp4Video) sidecar.replace_extension();
        sidecar += mGameAudioCaptureRequested ? ".audio.wav" : ".wav";
        std::error_code ec;
        if (!audio::exportmux::publishNewOutput(wav, sidecar, ec)) {
            fail(ExportError::WriteFailed, "Unable to publish the export audio WAV: " + ec.message());
            return false;
        }
        wav.clear(); // Publication consumed this reservation; the scratch name can already be reused.
        ports::logInfo("Export audio written to {}", core::util::pathToUtf8(sidecar));
    }
    discardAudioScratch();
    return true;
}

bool ReplayExportDriver::captureWriterCompletion() {
    if (!mCoordinator.isWriterReadyForCompletionAck()) return false;
    mStagedVideoOwned = mPlan && isVideoStage(mPlan->outputPath, mPlan->settings.outputDirectory);
    return true;
}

void ReplayExportDriver::tick() try {
    if (!isActive()) return;
    ++mDriverTicks;
    auto const coordinatorStatus = mCoordinator.status();
    if (mPhase == Phase::Finalizing || mPhase == Phase::Cancelling) {
        if (mPhase == Phase::Finalizing && captureWriterCompletion()) {
            // Measured before the audio mux, which does not scale with the rendered pixels.
            if (mPlan) {
                // Parked time is left out so pauses do not skew the throughput the estimate learns from.
                std::chrono::duration<double> const elapsed =
                    mPauseClock.activeElapsed(std::chrono::steady_clock::now());
                if (mPlatform.recordExportThroughput) {
                    mPlatform.recordExportThroughput(
                        exportWorkPixels(mPlan->settings, mPlan->frameCount),
                        elapsed.count()
                    );
                }
                // Before the audio mux, so the file holds only the video stream the estimate's video part predicts.
                auto const videoBytes = measureExportedVideoBytes(*mPlan);
                if (!videoBytes) {
                    fail(ExportError::WriteFailed, "Export writer output is missing, empty or incomplete");
                    return;
                }
                if (mPlatform.recordExportSize) {
                    mPlatform.recordExportSize(
                        sizeCorrectionKey(mPlan->settings),
                        videoBytes,
                        estimateVideoMidpointBytes(mPlan->settings, mPlan->frameCount, mStartedEncoderName)
                    );
                }
            }
            // The writer has closed its output; audio jobs still need to publish the final video or sidecar.
            if (!finalizeAudio()) return;
            auto const finalBytes = mPlan ? measureExportedVideoBytes(*mPlan) : 0;
            if (!finalBytes) {
                fail(ExportError::WriteFailed, "Final export output is missing, empty or incomplete");
                return;
            }
            if (!mCoordinator.acknowledgeCompletion(finalBytes, mPlan->outputPath)) return;
            auto const finalElapsed =
                std::chrono::duration<double>(mPauseClock.activeElapsed(std::chrono::steady_clock::now())).count();
            mExportAudioTracks.clear();
            restoreReplayState();
            updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
            mPhase = Phase::Completed;
            ports::logInfo(
                "Video export completed: {} frames written to {} ({} bytes in {:.2f}s)",
                mNextFrameIndex,
                mPlan ? core::util::pathToUtf8(mPlan->outputPath) : std::string{},
                finalBytes,
                finalElapsed
            );
        } else if (coordinatorStatus.state == ExportState::Cancelled) {
            mExportAudioTracks.clear();
            restoreReplayState();
            discardAudioScratch();
            updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
            mPhase = Phase::Cancelled;
        } else if (coordinatorStatus.state == ExportState::Faulted) {
            mExportAudioTracks.clear();
            restoreReplayState();
            discardAudioScratch();
            updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
            mPhase = Phase::Faulted;
        }
        return;
    }
    if (!mPlan || !mRenderBoundary) {
        fail(ExportError::CaptureUnavailable, "The offline render boundary is no longer available");
        return;
    }
    if (coordinatorStatus.state == ExportState::Faulted) {
        closeCapture(true);
        restoreReplayState();
        discardAudioScratch();
        updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
        mPhase = Phase::Faulted;
        return;
    }
    if (coordinatorStatus.state == ExportState::Cancelled) {
        closeCapture(true);
        restoreReplayState();
        discardAudioScratch();
        updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
        mPhase = Phase::Cancelled;
        return;
    }

    auto const boundaryStatus = mRenderBoundary->status();
    if (boundaryStatus.state == OfflineRenderBoundaryState::Faulted) {
        fail(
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
        if (mReadyFrames.empty() && mRenderBoundary->isDrained()) finish();
        return;
    }

    while (mPhase == Phase::Rendering) {
        auto frame = mPlan->frame(mNextFrameIndex);
        if (!frame) {
            fail(ExportError::InvalidTimeline, "The export frame plan ended unexpectedly");
            return;
        }

        mAtFrameBoundary = false;
        switch (mRenderBoundary->advance(*frame)) {
        case OfflineRenderStepResult::Waiting:
        case OfflineRenderStepResult::Backpressured:
            waitFor(mRenderBoundary->lastWaitReason());
            return;
        case OfflineRenderStepResult::Failed: {
            auto const status = mRenderBoundary->status();
            fail(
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
                if (!mRenderBoundary->beginDrain()) {
                    fail(ExportError::CaptureFailed, "The offline renderer could not enter its drain phase");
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
    if (mPlatform.applyExportEcoMode) mPlatform.applyExportEcoMode(false);
    throw;
}

void ReplayExportDriver::cancel() try {
    if (!isActive() && mPhase != Phase::Faulted) return;
    if (mPhase == Phase::Cancelling) return;
    bool const preserveFailure = mPhase == Phase::Faulted || mCoordinator.status().state == ExportState::Faulted;
    ports::logInfo("Video export cancelled after {} frames", mNextFrameIndex);
    closeCapture(true);
    mCoordinator.cancel();
    restoreReplayState();
    discardAudioScratch();
    mStartedEncoderName.clear();
    if (!preserveFailure) {
        mPhase = Phase::Cancelling;
    } else {
        updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
    }
} catch (...) {
    if (mPlatform.applyExportEcoMode) mPlatform.applyExportEcoMode(false);
    throw;
}

bool ReplayExportDriver::pause() {
    if (mPhase != Phase::Rendering) return false;
    return mCoordinator.pause();
}

bool ReplayExportDriver::resume() {
    // The frame loop unparks on its next tick.
    return mPhase == Phase::Rendering && mCoordinator.resume();
}

void ReplayExportDriver::reset() {
    if (isActive() || mPhase == Phase::Faulted) cancel();
    closeCapture(true);
    mStagedVideoOwned = mCoordinator.reset() || mStagedVideoOwned;
    updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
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

bool ReplayExportDriver::parkIfPaused(ExportState state) {
    auto const now = std::chrono::steady_clock::now();
    if (state == ExportState::Paused && mAtFrameBoundary) {
        if (!mParked) {
            // Paused time is charged to no wait reason, so the wait profile only covers the export's own work.
            accumulateWait(now);
            mWaitCharged.reset();
            mParked = true;
            mPauseClock.setPaused(true, now);
            ports::logInfo("Video export paused before frame {}", mNextFrameIndex);
        }
        return true;
    }
    if (mParked) {
        mParked        = false;
        mWaitChargedAt = now;
        mPauseClock.setPaused(false, now);
        ports::logInfo("Video export resumed at frame {}", mNextFrameIndex);
    }
    return false;
}

bool ReplayExportDriver::isAvailable() const {
    if (!mRenderBoundary || !mPlatform.isIdleDetectionGuardInstalled || !mPlatform.isIdleDetectionGuardInstalled()) {
        return false;
    }
    if (mPlatform.isOfflineRenderClockAvailable) return mPlatform.isOfflineRenderClockAvailable();
    return !mPlatform.hookOfflineRenderClock
        || (mPlatform.isOfflineRenderClockInstalled && mPlatform.isOfflineRenderClockInstalled());
}

bool ReplayExportDriver::isActive() const {
    return mPhase == Phase::Rendering || mPhase == Phase::Draining || mPhase == Phase::Finalizing
        || mPhase == Phase::Cancelling;
}

ReplayExportDriver::SubmissionResult ReplayExportDriver::submitReadyFrames() {
    while (!mReadyFrames.empty()) {
        auto const result = mCoordinator.trySubmit(mReadyFrames.front());
        if (result == FrameWriterSubmitResult::Backpressured) return SubmissionResult::Backpressured;
        if (result != FrameWriterSubmitResult::Accepted) {
            fail(ExportError::WriteFailed, "The export frame writer rejected a captured frame");
            return SubmissionResult::Failed;
        }
        mReadyFrames.pop_front();
    }
    return SubmissionResult::Ready;
}

ReplayExportDriver::SubmissionResult ReplayExportDriver::collectDownloads() {
    auto const submission = submitReadyFrames();
    if (submission == SubmissionResult::Failed) return submission;

    // Draining even while backpressured is what keeps the boundary from re-rendering its armed sample forever.
    while (mReadyFrames.size() < ExportCaptureCapacity) {
        auto frame = mRenderBoundary->finishDownload();
        if (!frame) break;
        mReadyFrames.emplace_back(std::move(*frame));
    }
    return submitReadyFrames();
}

void ReplayExportDriver::waitFor(OfflineRenderWaitReason reason) {
    accumulateWait(std::chrono::steady_clock::now());
    mWaitCharged = reason;
    ++mWaitHits[static_cast<size_t>(reason)];
}

void ReplayExportDriver::reportWaitProfile() const {
    if (mDriverTicks == 0) return;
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
    ports::logDebug(
        "Export wait profile: frames={}, driverTicks={} ({:.2f}/frame), totalMs={:.0f} ({:.2f}/frame); {}",
        mNextFrameIndex,
        mDriverTicks,
        static_cast<double>(mDriverTicks) / static_cast<double>(frames),
        static_cast<double>(total) / 1000.0,
        static_cast<double>(total) / 1000.0 / static_cast<double>(frames),
        breakdown
    );
}

void ReplayExportDriver::accumulateWait(std::chrono::steady_clock::time_point now) {
    if (mWaitCharged && mWaitChargedAt != std::chrono::steady_clock::time_point{}) {
        mWaitMicros[static_cast<size_t>(*mWaitCharged)] +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now - mWaitChargedAt).count());
    }
    mWaitChargedAt = now;
}

ExportError ReplayExportDriver::mapBoundaryError(OfflineRenderBoundaryError error) const {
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

void ReplayExportDriver::finish() {
    closeCapture(false);
    if (!mCoordinator.finish()) {
        auto const status = mCoordinator.status();
        restoreReplayState();
        discardAudioScratch();
        if (status.state == ExportState::Cancelling) {
            mPhase = Phase::Cancelling;
        } else {
            updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
            mPhase = Phase::Faulted;
        }
        return;
    }
    restoreReplayState();
    mPhase = Phase::Finalizing;
}

void ReplayExportDriver::fail(ExportError error, std::string message) {
    ports::logError("Video export failed at frame {}: {}", mNextFrameIndex, message);
    // Audio can reject a job before the replay or renderer has been touched, or after both were restored.
    if (mPreviousPaused) closeCapture(true);
    else releaseExportTimingLease();
    if (mPhase == Phase::Finalizing) mCoordinator.failCompletion(error, std::move(message));
    else mCoordinator.fail(error, std::move(message));
    restoreReplayState();
    discardAudioScratch();
    // The writer has already completed when audio finalization fails; there is no cancellation left to poll.
    if (mPhase == Phase::Finalizing) {
        mExportAudioTracks.clear();
        updateExportActivity(false, mReplay, mPlatform.applyExportEcoMode);
        mPhase = Phase::Faulted;
        return;
    }
    mPhase = Phase::Cancelling;
}

void ReplayExportDriver::discardAudioScratch() {
    // Only reservations made by this job are ours. A failed capture can report an unrelated or stale path.
    for (auto* scratch : {&mTemporaryAudioCapture, &mTemporaryAudioMix}) {
        if (scratch->empty()) continue;
        std::error_code ec;
        std::filesystem::remove(*scratch, ec);
        if (ec) {
            ports::logWarn(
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
        discardVideoStage(mPlan->outputPath, mPlan->settings.outputDirectory, owned);
        mPlan->outputPath.clear();
    }
}

void ReplayExportDriver::restoreReplayState() {
    // exportEnd is idempotent and must run on every exit path (success, cancel, fault); this is the common funnel.
    if (std::exchange(mGameAudioCaptureArmed, false)) mPlatform.exportEnd();
    if (!mPreviousPaused) return;
    visuals::setHudHiddenForExport(false);
    bool const previousPaused = *mPreviousPaused;
    mPreviousPaused.reset();
    if (mReplay.isActive()) {
        (void)mReplay.setPaused(previousPaused);
        mReplay.publishCompatSnapshot();
    }
}

void ReplayExportDriver::closeCapture(bool cancelled) {
    reportWaitProfile();
    if (mPlatform.takeOfflineReplayTickPacing) {
        auto const pacing = mPlatform.takeOfflineReplayTickPacing();
        if (pacing.requests != 0) {
            double const claims = static_cast<double>(std::max<uint64_t>(pacing.claims, 1));
            ports::logDebug(
                "Export native tick pacing: requests={}, claims={}, claimWait avg={:.2f}ms max={:.2f}ms",
                pacing.requests,
                pacing.claims,
                static_cast<double>(pacing.claimLatencyMicros) / 1000.0 / claims,
                static_cast<double>(pacing.maxClaimLatencyMicros) / 1000.0
            );
        }
    }
    setOfflineRenderActivityActive(false);
    if (mRenderBoundary) {
        if (cancelled) mRenderBoundary->cancel();
        else mRenderBoundary->close();
    }
    releaseExportTimingLease();
    mReadyFrames.clear();
}

} // namespace playback::exporting

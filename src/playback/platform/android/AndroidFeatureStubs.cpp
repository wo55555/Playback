#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/EcoModeJournal.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/utils/FfmpegProcess.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

namespace playback::editor::graphics {

// --- CameraRenderHooks.h ---

bool hookCameraRender(bool enable) {
    (void)enable;
    return false;
}

bool isCameraRenderInstalled() { return false; }

std::optional<keyframe::CameraRenderState> currentRendererCameraState() { return visuals::captureClientCamera(); }

std::optional<RenderCameraProjection> currentRenderCameraProjection() { return std::nullopt; }

void useSubmittedCameraProjection(bgfx::Frame const* frame) { (void)frame; }

} // namespace playback::editor::graphics

namespace playback::screen {

// --- RecordControlsHooks.h ---

void hookRecordControls(bool enable) { (void)enable; }

} // namespace playback::screen

namespace playback::audio::preview {

// --- PreviewAudio.h ---

void update(bool replayActive, bool replayPaused, bool replaySeeking, bool exporting) {
    (void)replayActive;
    (void)replayPaused;
    (void)replaySeeking;
    (void)exporting;
}

void reset() { resetPlaybackState(); }

} // namespace playback::audio::preview

namespace playback::exporting {

// --- OfflineRenderTimeHooks.h ---

void beginOfflineRenderTime() {}

void endOfflineRenderTime() {}

void advanceOfflineRenderTime(OfflineRenderClockKind kind, float deltaTicks, bool firstRender) {
    (void)kind;
    (void)deltaTicks;
    (void)firstRender;
}

void finishOfflineRenderTime() {}

void advanceOfflineRenderTimeForNativeFrame() {}

void releaseOfflineRenderTimeHooks() {}

// --- FfmpegVideoWriter.h ---

struct FfmpegVideoWriter::Impl {};

FfmpegVideoWriter::FfmpegVideoWriter(uint32_t capacity) { (void)capacity; }

FfmpegVideoWriter::~FfmpegVideoWriter() = default;

bool FfmpegVideoWriter::isAvailable() { return false; }

bool FfmpegVideoWriter::open(CompiledExportPlan const& plan) {
    (void)plan;
    return false;
}

FrameWriterSubmitResult FfmpegVideoWriter::trySubmit(visuals::CapturedFrame& frame) {
    (void)frame;
    return FrameWriterSubmitResult::Closed;
}

bool FfmpegVideoWriter::requestFinish() { return false; }

void FfmpegVideoWriter::requestCancel() {}

void FfmpegVideoWriter::wait() {}

FrameWriterStatus FfmpegVideoWriter::status() const { return {}; }

// --- EcoModeJournal.h ---

bool writeEcoModeJournal() noexcept { return false; }

void clearEcoModeJournal() noexcept {}

std::vector<std::filesystem::path> findInterruptedEcoModeJournals() noexcept { return {}; }

void discardEcoModeJournals(std::vector<std::filesystem::path> const& journals) noexcept { (void)journals; }

// --- EncoderDetection.h ---

void startEncoderDetection() {}

void stopEncoderDetection() {}

} // namespace playback::exporting

namespace playback::utils {

// --- FfmpegProcess.h ---

std::optional<uint32_t>
runFfmpeg(std::wstring const& arguments, std::filesystem::path const& logPath, uint32_t timeoutMs) {
    (void)arguments;
    (void)logPath;
    (void)timeoutMs;
    return std::nullopt;
}

} // namespace playback::utils

namespace playback::audio::exportmux {

// --- ExportAudioMuxer.h ---

bool muxAudioIntoVideo(
    std::filesystem::path const& videoPath,
    std::filesystem::path const& sidecarWav,
    exporting::ExportContainer   container,
    exporting::AudioCodec        codec,
    uint32_t                     bitrateKbps
) {
    (void)videoPath;
    (void)sidecarWav;
    (void)container;
    (void)codec;
    (void)bitrateKbps;
    return false;
}

} // namespace playback::audio::exportmux

namespace playback::audio::external {

// --- ExternalAudioCache.h ---

void setFfmpegSearchDirectory(std::filesystem::path directory) { (void)directory; }

std::shared_ptr<DecodedAudioAsset const> loadAudioFileSync(std::string const& utf8Path) {
    (void)utf8Path;
    return nullptr;
}

std::shared_ptr<DecodedAudioAsset const> getOrRequestAudioAsset(std::string const& utf8Path) {
    (void)utf8Path;
    return nullptr;
}

void clearAudioCache() {}

void shutdownAudioCache() {}

// --- ExternalAudioMixer.h ---

bool mixExternalAudioForExport(
    exporting::CompiledExportPlan const&                  plan,
    std::vector<state::editing::model::AudioTrack> const& tracks,
    std::filesystem::path const&                          gameAudioSidecarWav,
    std::filesystem::path const&                          outputWavPath
) {
    return mixExternalAudioForExportWithLoader(
        plan,
        tracks,
        gameAudioSidecarWav,
        outputWavPath,
        [](std::string const& path) { return loadAudioFileSync(path); }
    );
}

// --- ExternalAudioPreview.h ---

void updatePreview(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
) {
    (void)project;
    (void)replayTick;
    (void)playing;
    (void)seeking;
    (void)exporting;
    (void)masterVolume;
    (void)masterMuted;
}

void stopPreview() {}

void shutdownPreview() {}

} // namespace playback::audio::external

namespace playback::visuals {

// --- ExportFrameCapture.h ---

namespace {

class NullExportFrameCapture final : public IExportFrameCapture {
public:
    [[nodiscard]] bool
    openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t> alphaKey) override {
        (void)capacity;
        (void)downsample;
        (void)alphaKey;
        return false;
    }
    void               closeExportCapture() override {}
    [[nodiscard]] bool armExportCapture(FrameTicket const& ticket) override {
        (void)ticket;
        return false;
    }
    [[nodiscard]] std::optional<CapturedFrame> collectExportFrame(std::chrono::milliseconds wait) override {
        (void)wait;
        return std::nullopt;
    }
    [[nodiscard]] FrameTapStatus exportCaptureStatus() const override { return {}; }
    [[nodiscard]] bool           canCaptureSubmittedScene() const override { return false; }
    void                         pollFrameCapture() override {}
};

} // namespace

IExportFrameCapture& exportFrameCapture() {
    static NullExportFrameCapture instance;
    return instance;
}

// --- ReplayContainerKeepOpenHook.h ---

void setReplayContainerKeepOpen(bool enable) { (void)enable; }

void releaseReplayContainerKeepOpen() {}

uint64_t replayContainerKeepOpenOverrides() { return 0; }

// --- ClientCameraCapture.h ---

std::optional<keyframe::CameraRenderState> captureClientCamera() noexcept {
    auto const pose = platform::android::AndroidGameRuntime::instance().readLivePose();
    if (!pose.valid) {
        return std::nullopt;
    }
    return keyframe::CameraRenderState{
        pose.x,
        pose.y,
        pose.z,
        pose.yaw,
        pose.pitch,
        0.0f,
        pose.fov > 1.0f ? pose.fov : 70.0f,
    };
}

// --- ReplayHudVisibility.h ---

void hookReplayHudVisibility(bool enable) { (void)enable; }

// --- ReplayWorldEnvHooks.h ---

bool hookReplayWorldEnv(bool enable) {
    (void)enable;
    return false;
}

} // namespace playback::visuals

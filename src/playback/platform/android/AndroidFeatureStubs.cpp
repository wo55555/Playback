#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#if !defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/KeyMap.h"
#endif
#include "playback/exporting/EcoModeJournal.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderTimeHooks.h"
#include "playback/utils/FfmpegProcess.h"
#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"

#if !defined(PLAYBACK_ANDROID_PRELOADER)

namespace playback::editor::graphics {

// --- RendererLifecycle.h ---

bool isTimelineRenderingEnabled() { return false; }

bool isD3D12RendererActive() { return false; }

bool hookD3D12(bool enable) {
    (void)enable;
    // TODO(android-phase4): wire EGL / GLES overlay lifecycle hook when Android renderer backend is implemented.
    return false;
}

bool hookRendererInit(bool enable) {
    (void)enable;
    // TODO(android-phase4): wire Android renderer init lifecycle hook when GLES backend is implemented.
    return false;
}

bool waitForActiveDetours() { return false; }

// --- OverlayRenderer.h ---

namespace {

class NullOverlayRenderer final : public IOverlayRenderer {
public:
    void               setContext(state::EditorContext* context) override { (void)context; }
    void               requestReplayThumbnailCapture() override {}
    [[nodiscard]] bool saveReplayThumbnail(std::filesystem::path const& output) override {
        (void)output;
        return false;
    }
    [[nodiscard]] void* acquireReplayThumbnailTexture(std::filesystem::path const& path) override {
        (void)path;
        return nullptr;
    }
};

} // namespace

IOverlayRenderer& overlayRenderer() {
    static NullOverlayRenderer instance;
    return instance;
}

// --- ReplayMouseHook.h ---

bool hookReplayMouse(bool enable) {
    (void)enable;
    return false;
}

void setReplayMouseInputActive(bool active) { (void)active; }

void setReplayUIActive(bool active) { (void)active; }

void setReplayThirdPersonOrbitMode(bool enabled) { (void)enabled; }

void beginReplayMouseFrame(float displayWidth, float displayHeight, bool blockGameMouseInput) {
    (void)displayWidth;
    (void)displayHeight;
    (void)blockGameMouseInput;
}

void setReplayGameViewport(float left, float top, float right, float bottom) {
    (void)left;
    (void)top;
    (void)right;
    (void)bottom;
}

void setReplayGameViewportExclusion(float left, float top, float right, float bottom) {
    (void)left;
    (void)top;
    (void)right;
    (void)bottom;
}

void endReplayMouseFrame(void* window) { (void)window; }

void updateReplayMouseOwnership(ClientInstance& client) { (void)client; }

} // namespace playback::editor::graphics

namespace playback::editor::input {

// --- EditorInput.h ---

void syncFrame() {}

void setUiVisible(bool visible) { (void)visible; }

bool isUiVisible() { return false; }

void setGameInputCaptured(bool captured) { (void)captured; }

bool isGameInputCaptured() { return false; }

void setUiKeyboardCaptured(bool captured) { (void)captured; }

bool isUiKeyboardCaptured() { return false; }

bool routeKeyEvent(uint32_t keyCode, bool down, bool forceUi) {
    (void)keyCode;
    (void)down;
    (void)forceUi;
    return false;
}

void releaseKeysForFocusLoss() {}

void resetInputState() {}

bool shouldMCBEConsumeMouse() { return false; }

// --- KeyMap.h ---

void KeyMap::initialize() {}

bool KeyMap::pressed(EditorKeybind binding, bool repeat) {
    (void)binding;
    (void)repeat;
    return false;
}

std::string KeyMap::displayString(std::string const& actionName) {
    (void)actionName;
    return {};
}

std::string KeyMap::displayString(EditorKeybind binding) {
    (void)binding;
    return {};
}

} // namespace playback::editor::input

#endif // !defined(PLAYBACK_ANDROID_PRELOADER)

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

std::optional<EncoderCapabilities> detectedEncoderCapabilities() { return std::nullopt; }

EncoderCapabilities encoderCapabilitiesOrSoftware() {
    EncoderCapabilities caps;
    for (auto const codec : {
             ExportVideoCodec::H264,
             ExportVideoCodec::H265,
             ExportVideoCodec::Av1,
             ExportVideoCodec::Vp9,
             ExportVideoCodec::ProRes,
             ExportVideoCodec::Gif,
             ExportVideoCodec::Png,
         }) {
        if (char const* name = encoderNameFor(codec, ExportEncoderBackend::Software); name && *name != '\0') {
            caps.encoders.insert(name);
        }
    }
    return caps;
}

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

uint8_t DecodedAudioAsset::samplePeakRange(double startSec, double endSec) const noexcept {
    (void)startSec;
    (void)endSec;
    return 0;
}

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

} // namespace playback::visuals

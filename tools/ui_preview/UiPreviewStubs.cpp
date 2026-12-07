#include "playback/audio/ExportAudioMuxer.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/configuration/Config.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/KeyMap.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/screen/RecordDialogs.h"
#include "playback/utils/FfmpegProcess.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ui_preview {

namespace {

class PreviewPlatformHost final : public playback::ports::IPlatformHost {
public:
    void configure(std::filesystem::path repoRoot, std::filesystem::path tempRoot) {
        std::scoped_lock lock(mMutex);
        mRepoRoot = std::move(repoRoot);
        mTempRoot = std::move(tempRoot);
    }

    void setAndroidTouchProfile(bool isAndroidTouch) noexcept {
        mAndroidTouch.store(isAndroidTouch, std::memory_order_release);
    }

    [[nodiscard]] std::filesystem::path modDir() const override {
        std::scoped_lock lock(mMutex);
        return mTempRoot / "mod";
    }

    [[nodiscard]] std::filesystem::path dataDir() const override {
        std::scoped_lock lock(mMutex);
        return mTempRoot / "data";
    }

    [[nodiscard]] std::filesystem::path configDir() const override {
        std::scoped_lock lock(mMutex);
        return mTempRoot / "config";
    }

    [[nodiscard]] playback::configuration::Config& config() override { return mConfig; }

    void log(playback::ports::LogLevel level, std::string_view message) const override {
        if (level == playback::ports::LogLevel::Error || level == playback::ports::LogLevel::Fatal) {
            std::fprintf(stderr, "[ui-preview] %.*s\n", static_cast<int>(message.size()), message.data());
        }
    }

    [[nodiscard]] playback::ports::PlatformTraits traits() const noexcept override {
        if (mAndroidTouch.load(std::memory_order_acquire)) {
            return playback::ports::PlatformTraits{
                .defaultInputMode        = playback::ports::InputMode::Touch,
                .hasDesktopWindow        = false,
                .supportsExternalProcess = false,
                .caseSensitiveFs         = true,
                .supportsFilePicker      = false,
                .supportsRevealPath      = false,
                .supportsVideoEncoding   = false,
                .supportsExternalAudio   = false,
                .usesOverlayViewport     = true,
            };
        }
        return playback::ports::PlatformTraits{
            .defaultInputMode        = playback::ports::InputMode::MouseKeyboard,
            .hasDesktopWindow        = true,
            .supportsExternalProcess = true,
            .caseSensitiveFs         = false,
            .supportsFilePicker      = true,
            .supportsRevealPath      = true,
            .supportsVideoEncoding   = true,
            .supportsExternalAudio   = true,
            .usesOverlayViewport     = false,
        };
    }

    bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) override {
        (void)slot;
        (void)newFn;
        (void)oldFnOut;
        return false;
    }

    void
    requestFilePick(playback::ports::FilePickRequest request, playback::ports::FilePickCallback callback) override {
        (void)request;
        if (callback) callback(std::nullopt);
    }

    bool revealPath(std::filesystem::path const& path) override {
        (void)path;
        return false;
    }

    [[nodiscard]] playback::ports::UiFontPaths uiFontPaths() const override {
        std::scoped_lock             lock(mMutex);
        playback::ports::UiFontPaths paths;

        std::filesystem::path const             winFonts(L"C:\\Windows\\Fonts");
        constexpr std::array<wchar_t const*, 4> kWinFonts{
            L"msyh.ttc",
            L"msyh.ttf",
            L"simhei.ttf",
            L"segoeui.ttf",
        };
        for (wchar_t const* name : kWinFonts) {
            auto            candidate = winFonts / name;
            std::error_code ec;
            if (std::filesystem::exists(candidate, ec) && !ec) {
                paths.cjkFonts.push_back(std::move(candidate));
            }
        }

        if (!mRepoRoot.empty()) {
            auto            iconCandidate = mRepoRoot / "assets" / "fonts" / "lucide.ttf";
            std::error_code ec;
            if (std::filesystem::exists(iconCandidate, ec) && !ec) {
                paths.iconFont = std::move(iconCandidate);
            }
        }
        return paths;
    }

    bool requestDeferredWindowClose(void* nativeWindow) override {
        (void)nativeWindow;
        return false;
    }

    [[nodiscard]] std::string currentGameVersion() const override {
        return std::string(playback::profiles::kActiveProfile.mcVersion);
    }

    [[nodiscard]] int currentProtocolVersion() const override { return 924; }

private:
    mutable std::mutex              mMutex;
    std::filesystem::path           mRepoRoot;
    std::filesystem::path           mTempRoot;
    std::atomic<bool>               mAndroidTouch{false};
    playback::configuration::Config mConfig{};
};

class PreviewOverlayRenderer final : public playback::editor::graphics::IOverlayRenderer {
public:
    void setDefaultTexture(void* srv) {
        std::scoped_lock lock(mMutex);
        mDefaultTexture = srv;
    }

    void setPathTextures(std::unordered_map<std::string, void*> textures) {
        std::scoped_lock lock(mMutex);
        mPathTextures = std::move(textures);
    }

    void setContext(playback::state::EditorContext* context) override { (void)context; }

    void requestReplayThumbnailCapture() override {}

    [[nodiscard]] bool saveReplayThumbnail(std::filesystem::path const& output) override {
        (void)output;
        return false;
    }

    [[nodiscard]] void* acquireReplayThumbnailTexture(std::filesystem::path const& path) override {
        std::scoped_lock lock(mMutex);
        auto const       key = path.generic_string();
        if (auto it = mPathTextures.find(key); it != mPathTextures.end()) {
            return it->second;
        }
        return mDefaultTexture;
    }

private:
    mutable std::mutex                     mMutex;
    void*                                  mDefaultTexture{nullptr};
    std::unordered_map<std::string, void*> mPathTextures;
};

PreviewPlatformHost& previewHostInstance() {
    static PreviewPlatformHost instance;
    return instance;
}

PreviewOverlayRenderer& previewOverlayInstance() {
    static PreviewOverlayRenderer instance;
    return instance;
}

} // namespace

void configurePreviewHost(std::filesystem::path const& repoRoot, std::filesystem::path const& tempRoot) {
    auto& host = previewHostInstance();
    host.configure(repoRoot, tempRoot);
    playback::ports::setPlatformHost(&host);
}

void setPreviewHostProfile(bool isAndroidTouch) { previewHostInstance().setAndroidTouchProfile(isAndroidTouch); }

void setPreviewThumbnailTextures(void* defaultSrv, std::unordered_map<std::string, void*> perPathSrvs) {
    auto& overlay = previewOverlayInstance();
    overlay.setDefaultTexture(defaultSrv);
    overlay.setPathTextures(std::move(perPathSrvs));
}

void resetPreviewRuntimeState() {
    playback::audio::preview::reset();
    playback::screen::setRecordingIndicatorPosition(playback::configuration::RecordingIndicatorPosition::TopRight);
    playback::visuals::setReplayWeatherOverride(playback::visuals::ReplayWeatherMode::Recorded);
    for (size_t i = 0; i < playback::visuals::HudElementCount; ++i) {
        playback::visuals::setHudElementShown(static_cast<playback::visuals::HudElement>(i), true);
    }
}

} // namespace ui_preview

namespace playback::editor::graphics {

bool isTimelineRenderingEnabled() { return false; }

bool isD3D12RendererActive() { return false; }

bool hookD3D12(bool enable) {
    (void)enable;
    return false;
}

bool hookRendererInit(bool enable) {
    (void)enable;
    return false;
}

bool waitForActiveDetours() { return false; }

IOverlayRenderer& overlayRenderer() { return ui_preview::previewOverlayInstance(); }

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

bool hookCameraRender(bool enable) {
    (void)enable;
    return false;
}

bool isCameraRenderInstalled() { return false; }

std::optional<keyframe::CameraRenderState> currentRendererCameraState() {
    return keyframe::CameraRenderState{
        -368.700f,
        79.240f,
        -154.511f,
        -0.03f,
        0.05f,
        0.0f,
        96.8f,
    };
}

std::optional<RenderCameraProjection> currentRenderCameraProjection() { return std::nullopt; }

void useSubmittedCameraProjection(bgfx::Frame const* frame) { (void)frame; }

} // namespace playback::editor::graphics

namespace playback::editor::input {

void syncFrame() {}

void setUiVisible(bool visible) { (void)visible; }

bool isUiVisible() { return true; }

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
    switch (binding) {
    case EditorKeybind::TogglePlayback:
        return "Space";
    case EditorKeybind::AddKeyframe:
        return "K";
    case EditorKeybind::Undo:
        return "Ctrl+Z";
    case EditorKeybind::Redo:
        return "Ctrl+Y";
    case EditorKeybind::OpenExport:
        return "Ctrl+E";
    case EditorKeybind::SaveProject:
        return "Ctrl+S";
    case EditorKeybind::DeleteSelection:
        return "Del";
    case EditorKeybind::SelectTool:
        return "V";
    case EditorKeybind::RazorTool:
        return "C";
    case EditorKeybind::PenTool:
        return "P";
    default:
        return {};
    }
}

} // namespace playback::editor::input

namespace playback::visuals {

std::optional<keyframe::CameraRenderState> captureClientCamera() noexcept {
    return keyframe::CameraRenderState{
        -368.700f,
        79.240f,
        -154.511f,
        -0.03f,
        0.05f,
        0.0f,
        96.8f,
    };
}

namespace {

std::array<std::atomic<bool>, HudElementCount> gHudElementsShown{
    std::atomic<bool>{true},
    std::atomic<bool>{true},
    std::atomic<bool>{true},
    std::atomic<bool>{true},
    std::atomic<bool>{true},
    std::atomic<bool>{true},
    std::atomic<bool>{true},
    std::atomic<bool>{true},
};
std::atomic<bool>              gHudHiddenForExport{false};
std::atomic<bool>              gHudContextActive{true};
std::atomic<ReplayWeatherMode> gWeatherOverride{ReplayWeatherMode::Recorded};
std::atomic<bool>              gSolidSkyEnabled{false};
std::atomic<uint32_t>          gSolidSkyColor{0x00FF00};

[[nodiscard]] constexpr size_t hudElementIndex(HudElement element) noexcept { return static_cast<size_t>(element); }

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

void hookReplayHudVisibility(bool enable) { (void)enable; }

void setHudElementShown(HudElement element, bool shown) {
    size_t const idx = hudElementIndex(element);
    if (idx < gHudElementsShown.size()) {
        gHudElementsShown[idx].store(shown, std::memory_order_release);
    }
}

bool isHudElementShown(HudElement element) {
    size_t const idx = hudElementIndex(element);
    if (idx < gHudElementsShown.size()) {
        return gHudElementsShown[idx].load(std::memory_order_acquire);
    }
    return true;
}

void setHudHiddenForExport(bool hidden) { gHudHiddenForExport.store(hidden, std::memory_order_release); }

bool isWholeHudHiddenNow() { return gHudHiddenForExport.load(std::memory_order_acquire); }

bool isReplayHudContextActive() { return gHudContextActive.load(std::memory_order_acquire); }

bool isHudElementHiddenNow(HudElement element) {
    return isWholeHudHiddenNow() || (isReplayHudContextActive() && !isHudElementShown(element));
}

bool isNameTagHiddenNow(bool isPlayer) noexcept {
    if (!gHudContextActive.load(std::memory_order_acquire)) {
        return false;
    }
    auto const element = isPlayer ? HudElement::PlayerNameTags : HudElement::MobNameTags;
    return !gHudElementsShown[hudElementIndex(element)].load(std::memory_order_acquire);
}

bool hookReplayWorldEnv(bool enable) {
    (void)enable;
    return false;
}

void setReplayWorldEnvActive(bool active) noexcept { (void)active; }

void setReplayWorldTimeState(int recordedTimeTicks, bool daylightCycleRunning, float partialTick) noexcept {
    (void)recordedTimeTicks;
    (void)daylightCycleRunning;
    (void)partialTick;
}

void setReplayWorldTimeOverride(std::optional<double> overrideTimeTicks) noexcept { (void)overrideTimeTicks; }

void setReplayWeatherOverride(ReplayWeatherMode mode) noexcept {
    gWeatherOverride.store(mode, std::memory_order_release);
}

ReplayWeatherMode getReplayWeatherOverride() noexcept { return gWeatherOverride.load(std::memory_order_acquire); }

void setReplaySolidSky(bool enabled, uint32_t color) noexcept {
    gSolidSkyEnabled.store(enabled, std::memory_order_release);
    gSolidSkyColor.store(color & 0x00FFFFFFu, std::memory_order_release);
}

bool isReplaySolidSkyRendererSupported() noexcept { return true; }

ReplaySkyStatus getReplaySkyStatus() noexcept {
    bool const solid = gSolidSkyEnabled.load(std::memory_order_acquire);
    return ReplaySkyStatus{
        .solid  = solid,
        .color  = gSolidSkyColor.load(std::memory_order_acquire),
        .active = solid,
        .reason = ReplaySkyInactiveReason::None,
    };
}

ReplaySkyInactiveReason getReplaySolidSkyBlocker() noexcept { return ReplaySkyInactiveReason::None; }

IExportFrameCapture& exportFrameCapture() {
    static NullExportFrameCapture instance;
    return instance;
}

void setReplayContainerKeepOpen(bool enable) { (void)enable; }

void releaseReplayContainerKeepOpen() {}

uint64_t replayContainerKeepOpenOverrides() { return 0; }

void hookReplayEntityVisibility(bool enable) { (void)enable; }

void setEntityVisibility(EntityVisibilitySnapshot snapshot) { (void)snapshot; }

void clearEntityVisibility() {}

bool areReplayParticlesHidden() noexcept { return false; }

} // namespace playback::visuals

namespace playback::screen {

namespace {

std::atomic<RecordDialog>                              gActiveRecordDialog{RecordDialog::None};
std::atomic<configuration::RecordingIndicatorPosition> gIndicatorPos{
    configuration::RecordingIndicatorPosition::TopRight
};
std::atomic<configuration::RecordingIndicatorPosition> gLastVisibleIndicatorPos{
    configuration::RecordingIndicatorPosition::TopRight
};

} // namespace

void openRecordDialog(RecordDialog dialog) { gActiveRecordDialog.store(dialog, std::memory_order_release); }

bool isRecordDialogVisible() { return gActiveRecordDialog.load(std::memory_order_acquire) != RecordDialog::None; }

void drawRecordDialogs() { gActiveRecordDialog.store(RecordDialog::None, std::memory_order_release); }

void tickRecordDialogs() {}

void hookRecordControls(bool enable) { (void)enable; }

void setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition position) {
    gIndicatorPos.store(position, std::memory_order_release);
    if (position != configuration::RecordingIndicatorPosition::Hidden) {
        gLastVisibleIndicatorPos.store(position, std::memory_order_release);
    }
}

configuration::RecordingIndicatorPosition recordingIndicatorPosition() {
    return gIndicatorPos.load(std::memory_order_acquire);
}

void setRecordingIndicatorEnabled(bool enabled) {
    if (enabled) {
        gIndicatorPos.store(gLastVisibleIndicatorPos.load(std::memory_order_acquire), std::memory_order_release);
    } else {
        gIndicatorPos.store(configuration::RecordingIndicatorPosition::Hidden, std::memory_order_release);
    }
}

bool isRecordingIndicatorEnabled() {
    return recordingIndicatorPosition() != configuration::RecordingIndicatorPosition::Hidden;
}

} // namespace playback::screen

namespace playback::audio::preview {

namespace {

std::atomic<bool>  gMuted{false};
std::atomic<bool>  gClipMuted{false};
std::atomic<float> gVolume{1.0f};
std::atomic<bool>  gSilentWhilePaused{true};

} // namespace

void setMuted(bool muted) { gMuted.store(muted, std::memory_order_release); }

bool isMuted() { return gMuted.load(std::memory_order_acquire); }

void setClipMuted(bool muted) { gClipMuted.store(muted, std::memory_order_release); }

void setVolume(float volume) {
    float const clamped = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 1.0f;
    gVolume.store(clamped, std::memory_order_release);
}

float volume() { return gVolume.load(std::memory_order_acquire); }

void setSilentWhilePaused(bool silent) { gSilentWhilePaused.store(silent, std::memory_order_release); }

bool isSilentWhilePaused() { return gSilentWhilePaused.load(std::memory_order_acquire); }

void update(bool replayActive, bool replayPaused, bool replaySeeking, bool exporting) {
    (void)replayActive;
    (void)replayPaused;
    (void)replaySeeking;
    (void)exporting;
}

bool shouldDropNewSounds() { return false; }

void reset() {
    gMuted.store(false, std::memory_order_release);
    gClipMuted.store(false, std::memory_order_release);
    gVolume.store(1.0f, std::memory_order_release);
    gSilentWhilePaused.store(true, std::memory_order_release);
}

} // namespace playback::audio::preview

namespace playback::audio::external {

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

double effectiveAudioClipDurationSeconds(
    state::editing::model::AudioClip const& clip,
    DecodedAudioAsset const*                asset
) noexcept {
    double const requested = std::isfinite(clip.durationSeconds) ? std::max(0.0, clip.durationSeconds) : 0.0;
    if (!asset || asset->state != AudioLoadState::Ready) {
        return requested;
    }
    double const trimStart = std::isfinite(clip.trimStartSeconds) ? std::max(0.0, clip.trimStartSeconds) : 0.0;
    double const remaining = std::max(0.0, asset->durationSeconds - trimStart);
    if (requested > 0.0) {
        return std::min(requested, remaining);
    }
    return remaining;
}

bool hasPlayableExternalAudio(std::vector<state::editing::model::AudioTrack> const& tracks) noexcept {
    for (auto const& track : tracks) {
        if (!track.enabled || track.muted || !std::isfinite(track.volume) || track.volume <= 0.0f) {
            continue;
        }
        for (auto const& clip : track.clips) {
            if (!clip.muted && std::isfinite(clip.volume) && clip.volume > 0.0f && !clip.filePath.empty()) {
                return true;
            }
        }
    }
    return false;
}

} // namespace playback::audio::external

namespace playback::audio::exportmux {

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

namespace playback::exporting {

void startEncoderDetection() {}

void stopEncoderDetection() {}

std::optional<EncoderCapabilities> detectedEncoderCapabilities() { return encoderCapabilitiesOrSoftware(); }

EncoderCapabilities encoderCapabilitiesOrSoftware() {
    EncoderCapabilities caps;
    auto const          insert = [&](ExportVideoCodec codec, ExportEncoderBackend backend) {
        if (char const* name = encoderNameFor(codec, backend); name && *name != '\0') {
            caps.encoders.insert(name);
        }
    };
    insert(ExportVideoCodec::H264, ExportEncoderBackend::Software);
    insert(ExportVideoCodec::H265, ExportEncoderBackend::Software);
    insert(ExportVideoCodec::Png, ExportEncoderBackend::Software);
    return caps;
}

void applyExportEcoMode(bool active) noexcept { (void)active; }

void recoverEcoModeAfterInterruptedExport() noexcept {}

} // namespace playback::exporting

namespace playback::utils {

std::optional<uint32_t>
runFfmpeg(std::wstring const& arguments, std::filesystem::path const& logPath, uint32_t timeoutMs) {
    (void)arguments;
    (void)logPath;
    (void)timeoutMs;
    return std::nullopt;
}

} // namespace playback::utils

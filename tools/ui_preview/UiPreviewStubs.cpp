#include "playback/audio/PreviewAudio.h"
#include "playback/configuration/Config.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/OverlayRenderer.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayMouseHook.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/input/EditorInputState.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportEcoMode.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/game/System.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/ui/HostUi.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtf8.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"
#include "../../tests/fakes/FakeGame.h"

#include <algorithm>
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

playback::core::ui::PlatformTraits androidPreviewTraits() noexcept {
    return playback::core::ui::PlatformTraits{
        .defaultInputMode           = playback::core::ui::InputMode::Touch,
        .hasDesktopWindow           = false,
        .supportsExternalProcess    = false,
        .caseSensitiveFs            = true,
        .supportsFilePicker         = true,
        .supportsRevealPath         = true,
        .supportsVideoEncoding      = true,
        .supportsGameAudioCapture   = false, // Android enables this only after capture initialization succeeds.
        .supportsExternalAudio      = true,
        .usesOverlayViewport        = true,
        .exportsAtNativeSurfaceSize = false,
        .supportsCameraRoll         = false,
        .supportsHideParticles      = false,
    };
}

namespace {

std::mutex gProfileMutex;
std::optional<playback::core::ui::PlatformTraits> gAndroidTraits;
std::filesystem::path gRepoRoot;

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

PreviewOverlayRenderer& previewOverlayInstance() {
    static PreviewOverlayRenderer instance;
    return instance;
}

} // namespace

void configurePreviewHost(std::filesystem::path const& repoRoot, std::filesystem::path const& tempRoot) {
    using namespace playback;
    using core::util::pathToUtf8;
    gRepoRoot = repoRoot;
    auto& ctx = game::activeContext();
    game::fake::setGameVersion(ctx, std::string(profiles::kActiveProfile.mcVersion));
    game::fake::setRecordingInputs(ctx, {.protocolVersion = 924});
    game::fake::setStoragePaths(ctx, {
        .root = pathToUtf8(tempRoot / "mod"),
        .replays = pathToUtf8(tempRoot / "data"),
        .cache = pathToUtf8(tempRoot / "cache"),
        .config = pathToUtf8(tempRoot / "config"),
        .worldsRoot = pathToUtf8(tempRoot / "worlds"),
        .exports = pathToUtf8(tempRoot / "data" / "exports"),
    });
}

void setPreviewHostProfile(std::optional<playback::core::ui::PlatformTraits> androidTraits) {
    auto& ctx = playback::game::activeContext();
    playback::game::fake::setTouchPrimary(ctx, androidTraits.has_value());
    playback::game::fake::setPlatformName(ctx, androidTraits ? "android" : "windows");
    std::scoped_lock lock(gProfileMutex);
    gAndroidTraits = androidTraits;
}

void setPreviewThumbnailTextures(void* defaultSrv, std::unordered_map<std::string, void*> perPathSrvs) {
    auto& overlay = previewOverlayInstance();
    overlay.setDefaultTexture(defaultSrv);
    overlay.setPathTextures(std::move(perPathSrvs));
}

void resetPreviewRuntimeState() {
    playback::audio::preview::resetState();
    if (!playback::audio::preview::reset()) {
        playback::log::warn(playback::game::activeContext(), "Failed to reset preview audio");
    }
    playback::screen::setRecordingIndicatorPosition(playback::configuration::RecordingIndicatorPosition::TopRight);
    playback::visuals::setReplayWeatherOverride(playback::visuals::ReplayWeatherMode::Recorded);
    playback::visuals::setReplaySolidSkySupportProbe([]() noexcept { return true; });
    playback::visuals::setReplaySolidSkyHooksReady(true);
    playback::visuals::setReplayHudContextActive(true);
    for (size_t i = 0; i < playback::visuals::HudElementCount; ++i) {
        playback::visuals::setHudElementShown(static_cast<playback::visuals::HudElement>(i), true);
    }
}

} // namespace ui_preview

namespace playback::ui {

core::ui::PlatformTraits traits() noexcept {
    std::scoped_lock lock(ui_preview::gProfileMutex);
    if (ui_preview::gAndroidTraits) return *ui_preview::gAndroidTraits;
    return {
        .defaultInputMode = core::ui::InputMode::MouseKeyboard,
        .hasDesktopWindow = true,
        .supportsExternalProcess = true,
        .supportsFilePicker = true,
        .supportsRevealPath = true,
        .supportsVideoEncoding = true,
        .supportsExternalAudio = true,
    };
}

void requestFilePick(core::ui::FilePickRequest, core::ui::FilePickCallback callback) {
    if (callback) callback(std::nullopt);
}

bool revealPath(std::filesystem::path const&) { return false; }
bool requestDeferredWindowClose() { return false; }

core::ui::UiFontPaths uiFontPaths() {
    core::ui::UiFontPaths paths;
    std::filesystem::path const winFonts(L"C:\\Windows\\Fonts");
    std::error_code ec;
    for (auto name : {L"msyh.ttc", L"msyh.ttf", L"simhei.ttf", L"segoeui.ttf"}) {
        auto candidate = winFonts / name;
        if (std::filesystem::exists(candidate, ec)) paths.cjkFonts.push_back(std::move(candidate));
    }
    auto icon = ui_preview::gRepoRoot / "assets" / "fonts" / "lucide.ttf";
    if (std::filesystem::exists(icon, ec)) paths.iconFont = std::move(icon);
    return paths;
}

} // namespace playback::ui

namespace playback::editor::graphics {

bool isTimelineRenderingEnabled() { return false; }

IOverlayRenderer& overlayRenderer() { return ui_preview::previewOverlayInstance(); }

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

void useSubmittedCameraProjection() {}

} // namespace playback::editor::graphics

namespace playback::editor::input {

void syncFrame() {}

void setUiVisible(bool visible) { detail::storeUiVisible(visible); }

void setGameInputCaptured(bool captured) { (void)detail::exchangeGameInputCaptured(captured); }

bool routeKeyEvent(uint32_t keyCode, bool down, bool forceUi) {
    (void)keyCode;
    (void)down;
    (void)forceUi;
    return false;
}

void releaseKeysForFocusLoss() {}

void resetInputState() { detail::resetVisibilityAtomics(); }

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

void hookReplayHudVisibility(bool enable) { (void)enable; }

bool hookReplayWorldEnv(bool enable) {
    (void)enable;
    return false;
}

bool setReplayContainerKeepOpen(bool) { return true; }

bool containerKeepOpen::isInstalled() noexcept { return false; }

bool containerKeepOpen::isAvailable() noexcept { return false; }

void releaseReplayContainerKeepOpen() {}

uint64_t replayContainerKeepOpenOverrides() { return 0; }

bool tryHookReplayEntityVisibility(bool enable) { return !enable; }

void hookReplayEntityVisibility(bool enable) { (void)tryHookReplayEntityVisibility(enable); }

void setEntityVisibility(EntityVisibilitySnapshot snapshot) { (void)snapshot; }

void clearEntityVisibility() {}

bool areReplayParticlesHidden() noexcept { return false; }

} // namespace playback::visuals

namespace playback::screen {

namespace {

std::atomic<configuration::RecordingIndicatorPosition> gIndicatorPos{
    configuration::RecordingIndicatorPosition::TopRight
};
std::atomic<configuration::RecordingIndicatorPosition> gLastVisibleIndicatorPos{
    configuration::RecordingIndicatorPosition::TopRight
};

} // namespace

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

namespace playback::exporting {

void applyExportEcoMode(bool active) noexcept { (void)active; }

void recoverEcoModeAfterInterruptedExport() noexcept {}

} // namespace playback::exporting

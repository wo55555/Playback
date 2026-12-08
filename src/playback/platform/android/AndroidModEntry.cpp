#if defined(PLAYBACK_ANDROID_PRELOADER)

#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/configuration/Config.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/PacketReplaySession.h"
#include "playback/core/ui/FloatingPillModel.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/editor/ui/components/TouchCameraRig.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/io/ReplayLibrary.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/android/AndroidPlatformHost.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"
#include "playback/platform/android/runtime/AndroidReplayStore.h"
#include "playback/platform/common/LibzipArchive.h"
#include "playback/platform/common/StbImageCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/screen/RecordDialogs.h"
#include "playback/screen/select_replay/SelectReplayScreen.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/ui/component/Button.h"
#include "playback/ui/foundation/Context.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "imgui.h"

#include <pl/Mod.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace playback::editor::graphics {

bool hookCameraRender(bool enable) {
    (void)enable;
    return false;
}

bool isCameraRenderInstalled() { return false; }

std::optional<keyframe::CameraRenderState> currentRendererCameraState() { return visuals::captureClientCamera(); }

std::optional<RenderCameraProjection> currentRenderCameraProjection() { return std::nullopt; }

void useSubmittedCameraProjection(bgfx::Frame const* frame) { (void)frame; }

} // namespace playback::editor::graphics

namespace playback::visuals {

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

namespace {

static_assert(HudElementCount == 8, "Update gHudElementsShown initializers");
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
std::atomic<bool>              gHudContextActive{false};
std::atomic<ReplayWeatherMode> gWeatherOverride{ReplayWeatherMode::Recorded};

[[nodiscard]] constexpr size_t hudElementIndex(HudElement element) noexcept { return static_cast<size_t>(element); }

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
    (void)enabled;
    (void)color;
}

bool isReplaySolidSkyRendererSupported() noexcept { return false; }

ReplaySkyStatus getReplaySkyStatus() noexcept {
    return ReplaySkyStatus{
        .solid  = false,
        .color  = 0x00FF00,
        .active = false,
        .reason = ReplaySkyInactiveReason::Renderer,
    };
}

ReplaySkyInactiveReason getReplaySolidSkyBlocker() noexcept { return ReplaySkyInactiveReason::Renderer; }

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

namespace playback::platform::android {

namespace {

void setHudContextActiveFromState(state::EditorState const& state) noexcept {
    bool const active = state.editorVisible || exporting::isExportActive(state.exportStatus.state);
    visuals::gHudContextActive.store(active, std::memory_order_release);
}

[[nodiscard]] std::string localizedHudLabel(char const* key, char const* fallback) {
    std::string text = i18n::tr(key);
    if (text.empty() || text == key) {
        return fallback;
    }
    return text;
}

void drawFloatingGlassPill(
    int                                surfaceW,
    int                                surfaceH,
    float                              dpiScale,
    bool                               recording,
    int                                recordedTicks,
    bool                               inWorld,
    core::ui::FloatingPillState&       pill,
    core::recording::RecordingEngine&  recordingEngine,
    core::replay::PacketReplaySession& replaySession,
    state::EditorController&           controller
) {
    core::ui::FloatingPillInput const input{
        .surfaceW      = surfaceW,
        .surfaceH      = surfaceH,
        .dpiScale      = dpiScale,
        .safeArea      = AndroidEglOverlay::instance().safeAreaInsets(),
        .inWorld       = inWorld,
        .recording     = recording,
        .recordedTicks = recordedTicks,
    };
    core::ui::FloatingPillLayout const layout = core::ui::solveFloatingPillLayout(input, pill);
    if (!layout.visible) {
        AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
        return;
    }

    std::string const recText =
        recording ? core::ui::formatFloatingPillDuration(recordedTicks) : localizedHudLabel("android.hud.rec", "REC");

    // Context-aware default placement when not manually dragged:
    // - On menus: top-center (symmetric above the title logo, clear of top-right Social button).
    // - In-world: top-right (clear sky, keeping Minecraft's top-center Emote/Chat/Pause buttons unblocked).
    ImGui::SetNextWindowPos(
        ImVec2(layout.anchorX, layout.anchorY),
        layout.shouldAutoAnchor ? ImGuiCond_Always : ImGuiCond_FirstUseEver,
        ImVec2(layout.pivotX, layout.pivotY)
    );

    auto const& themeColors = playback::ui::ctx().theme.colors;
    float const pulse =
        (inWorld && recording) ? (0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f)) : 0.0f;
    ImVec4 const winBgCol = (inWorld && recording)
                              ? ImGui::ColorConvertU32ToFloat4(IM_COL32(62, 18, 26, static_cast<int>(205 + 22 * pulse)))
                              : playback::ui::toImVec4(themeColors.glassSurfaceElevated);
    ImVec4 const borderCol =
        (inWorld && recording)
            ? ImGui::ColorConvertU32ToFloat4(IM_COL32(248, 92, 100, static_cast<int>(165 + 75 * pulse)))
            : playback::ui::toImVec4(themeColors.outlineVariant);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(layout.padPx, layout.padPx));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(layout.itemGapPx, layout.itemGapPx));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, layout.outerCornerRadiusPx);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, winBgCol);
    ImGui::PushStyleColor(ImGuiCol_Border, borderCol);

    constexpr ImGuiWindowFlags kPillFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                          | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                          | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
                                          | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysAutoResize;

    if (ImGui::Begin("##playback_android_pill", nullptr, kPillFlags)) {
        if (pill.collapsed) {
            static bool   sChipDragging = false;
            static ImVec2 sChipDragOrigin{};

            bool const chipClicked = (inWorld && recording) ? playback::ui::button(
                                                                  "##expand_pill",
                                                                  playback::ui::ButtonProps{
                                                                      .label    = recText,
                                                                      .icon     = ICON_VIDEO,
                                                                      .variant  = playback::ui::ButtonVariant::Danger,
                                                                      .size     = core::ui::ButtonSize::Sm,
                                                                      .shape    = core::ui::ShapeRole::Pill,
                                                                      .selected = true,
                                                                      .explicitHeightPx = layout.visualButtonHeightPx,
                                                                  }
                                                              )
                                                            : playback::ui::iconButton(
                                                                  "##expand_pill",
                                                                  inWorld ? ICON_PLAY : ICON_FOLDER_OPEN,
                                                                  playback::ui::ButtonProps{
                                                                      .variant = playback::ui::ButtonVariant::Glass,
                                                                      .size    = core::ui::ButtonSize::Sm,
                                                                      .shape   = core::ui::ShapeRole::Circle,
                                                                      .explicitHeightPx = layout.visualButtonHeightPx,
                                                                  }
                                                              );
            if (ImGui::IsItemActivated()) {
                sChipDragging   = false;
                sChipDragOrigin = ImGui::GetWindowPos();
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                ImVec2 const dragDelta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
                float const  slop      = layout.dragSlopPx;
                if (sChipDragging || (dragDelta.x * dragDelta.x + dragDelta.y * dragDelta.y) > (slop * slop)) {
                    sChipDragging  = true;
                    pill.userMoved = true;
                    ImGui::SetWindowPos(
                        ImVec2(sChipDragOrigin.x + dragDelta.x, sChipDragOrigin.y + dragDelta.y),
                        ImGuiCond_Always
                    );
                }
            }
            if (chipClicked) {
                if (!sChipDragging) {
                    if (inWorld) {
                        pill.collapsed = false;
                    } else {
                        controller.openBrowser();
                    }
                }
                sChipDragging = false;
            } else if (!ImGui::IsItemActive()) {
                sChipDragging = false;
            }
        } else {
            ImVec2 const dragSz     = ImGui::CalcTextSize(ICON_DRAG);
            ImVec2 const dragCursor = ImGui::GetCursorScreenPos();
            float const  scale      = std::max(1.0f, dpiScale);
            ImGui::Dummy(ImVec2(dragSz.x + 2.0f * scale, layout.visualButtonHeightPx));
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(dragCursor.x, dragCursor.y + (layout.visualButtonHeightPx - dragSz.y) * 0.5f),
                playback::ui::toImU32(themeColors.onSurfaceMuted),
                ICON_DRAG
            );
            ImGui::SameLine();

            std::string const replaysLabel = localizedHudLabel("android.hud.replays", "Replays");
            if (playback::ui::button(
                    "##pill_replays",
                    playback::ui::ButtonProps{
                        .label            = replaysLabel,
                        .icon             = ICON_FOLDER_OPEN,
                        .variant          = playback::ui::ButtonVariant::Secondary,
                        .size             = core::ui::ButtonSize::Sm,
                        .shape            = core::ui::ShapeRole::Pill,
                        .explicitHeightPx = layout.visualButtonHeightPx,
                    }
                )) {
                controller.openBrowser();
            }
            ImGui::SameLine();

            if (inWorld) {
                std::string const editorLabel = localizedHudLabel("android.hud.editor", "Editor");
                if (playback::ui::button(
                        "##pill_editor",
                        playback::ui::ButtonProps{
                            .label            = editorLabel,
                            .icon             = ICON_PLAY,
                            .variant          = playback::ui::ButtonVariant::Primary,
                            .size             = core::ui::ButtonSize::Sm,
                            .shape            = core::ui::ShapeRole::Pill,
                            .explicitHeightPx = layout.visualButtonHeightPx,
                        }
                    )) {
                    controller.closeBrowser();
                    replaySession.enterLiveSession();
                }
                ImGui::SameLine();

                if (playback::ui::button(
                        "##pill_rec",
                        playback::ui::ButtonProps{
                            .label            = recText,
                            .icon             = ICON_VIDEO,
                            .variant          = playback::ui::ButtonVariant::Danger,
                            .size             = core::ui::ButtonSize::Sm,
                            .shape            = core::ui::ShapeRole::Pill,
                            .selected         = recording,
                            .explicitHeightPx = layout.visualButtonHeightPx,
                        }
                    )) {
                    if (recording) {
                        if (recordingEngine.finishToPending()) {
                            screen::openRecordDialog(screen::RecordDialog::SaveName);
                        }
                    } else {
                        (void)recordingEngine.startRecording();
                    }
                }
                ImGui::SameLine();
            }

            if (playback::ui::iconButton(
                    "##collapse_pill",
                    ICON_CHEVRONS_LEFT,
                    playback::ui::ButtonProps{
                        .variant          = playback::ui::ButtonVariant::Ghost,
                        .size             = core::ui::ButtonSize::Sm,
                        .shape            = core::ui::ShapeRole::Circle,
                        .explicitHeightPx = layout.visualButtonHeightPx,
                    }
                )) {
                pill.collapsed = true;
            }
        }

        ImVec2                winPos  = ImGui::GetWindowPos();
        ImVec2 const          winSize = ImGui::GetWindowSize();
        core::ui::RectF const clamped =
            core::ui::clampFloatingPillRect(winPos.x, winPos.y, winSize.x, winSize.y, input);
        if (std::abs(clamped.x - winPos.x) > 0.5f || std::abs(clamped.y - winPos.y) > 0.5f) {
            winPos = ImVec2(clamped.x, clamped.y);
            ImGui::SetWindowPos(winPos, ImGuiCond_Always);
        }
        bool const userDragging = !layout.shouldAutoAnchor && ImGui::IsMouseDown(ImGuiMouseButton_Left);
        core::ui::registerFloatingPillPosition(pill, clamped.x, clamped.y, userDragging, layout.dragSlopPx);

        AndroidInputBridge::instance().setHudPillRect(clamped.x, clamped.y, clamped.right(), clamped.bottom(), true);
    } else {
        AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
    }
    ImGui::End();

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
}

void drawReplayWorldTransitionToast(int surfaceW, int surfaceH, float dpiScale, std::string const& banner) {
    if (banner.empty() || surfaceW <= 0 || surfaceH <= 0) {
        return;
    }

    float const scale = std::max(1.0f, dpiScale);
    auto const  safe  = AndroidEglOverlay::instance().safeAreaInsets();

    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(surfaceW) * 0.5f, safe.top + 14.0f * scale),
        ImGuiCond_Always,
        ImVec2(0.5f, 0.0f)
    );

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 8.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 18.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(18, 22, 30, 220));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(96, 165, 250, 140));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(240, 244, 250, 255));

    constexpr ImGuiWindowFlags kToastFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
        | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
        | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs;

    if (ImGui::Begin("##playback_replay_world_toast", nullptr, kToastFlags)) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(96, 165, 250, 255));
        ImGui::TextUnformatted(ICON_PLAY);
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 8.0f * scale);
        ImGui::TextUnformatted(banner.c_str());
    }
    ImGui::End();

    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(3);
}

} // namespace

class PlaybackAndroidMod {
public:
    static PlaybackAndroidMod& instance() {
        static PlaybackAndroidMod mod;
        return mod;
    }

    bool load(pl::mod::ModContext& ctx) {
        mModId      = ctx.id();
        mModDir     = ctx.modRootPath();
        mHost       = std::make_unique<AndroidPlatformHost>(mModDir, &ctx.logger());
        mZipArchive = std::make_unique<common::LibzipArchive>();
        ports::setPlatformHost(mHost.get());
        ports::setZipArchive(mZipArchive.get());

        state::loadIgnoredCustomPacketsPreference();
        state::loadRecordingIndicatorPreference();

        auto const langDir = mModDir / "lang";
        if (auto res = i18n::loadDirectory(langDir, mHost->config().locale); !res.ok) {
            mHost->log(ports::LogLevel::Warn, "Android i18n load warning: " + res.error);
        } else {
            ports::logInfo(
                "Loaded Android i18n: locales={}, entries={}, active={}",
                res.loadedLocales,
                res.loadedEntries,
                i18n::Catalog::instance().activeLocale()
            );
        }

        return true;
    }

    bool enable(pl::mod::ModContext& ctx) {
        if (!mHost) {
            if (!load(ctx)) {
                return false;
            }
        } else if (ports::tryPlatformHost() != mHost.get()) {
            ports::setPlatformHost(mHost.get());
        }
        if (!mZipArchive) {
            mZipArchive = std::make_unique<common::LibzipArchive>();
        }
        if (!ports::hasZipArchive()) {
            ports::setZipArchive(mZipArchive.get());
        }

        mEnabled.store(true, std::memory_order_release);
        mAlive = std::make_shared<std::atomic<bool>>(true);

        bool const runtimeOk = AndroidGameRuntime::instance().initialize();
        {
            auto gameVersion = AndroidGameRuntime::instance().currentMajorLine();
            if (gameVersion.empty() || gameVersion == "unknown") {
                gameVersion = std::string(profiles::activeTargetProfile().mcVersion);
            }
            mHost->setRuntimeVersionInfo(std::move(gameVersion), profiles::activeTargetProfile().mcCode);
        }
        AndroidInputBridge::instance().install();
        bool const eglHooked = AndroidEglOverlay::instance().installHook();
        mRenderThreadIdHash.store(0, std::memory_order_release);
        mThumbnailRequestedForRecording = false;

        mEditorContext   = std::make_unique<state::EditorContext>();
        mRuntimePort     = std::make_unique<AndroidGameRuntimePort>();
        mRecordingEngine = std::make_unique<core::recording::RecordingEngine>(*mRuntimePort);
        mRecordingEngine->setThumbnailCaptureCallback([this]() -> std::vector<uint8_t> {
            std::size_t const renderTid = mRenderThreadIdHash.load(std::memory_order_acquire);
            bool const        onRenderThread =
                renderTid != 0 && std::hash<std::thread::id>{}(std::this_thread::get_id()) == renderTid;
            std::vector<uint8_t> rgba;
            int                  w = 0;
            int                  h = 0;
            bool                 gotFrame =
                AndroidEglOverlay::instance().consumeCapturedReplayThumbnailRgba(rgba, w, h, onRenderThread ? 0 : 400);
            if (!gotFrame && !onRenderThread) {
                gotFrame = AndroidEglOverlay::instance().captureNextFrameRgba(rgba, w, h, 600, true);
            }
            if (!gotFrame || w <= 0 || h <= 0) {
                return {};
            }
            std::vector<uint8_t> png;
            if (!common::encodeRgbaPngToMemory(
                    static_cast<uint32_t>(w),
                    static_cast<uint32_t>(h),
                    rgba.data(),
                    static_cast<uint32_t>(w) * 4u,
                    png,
                    true
                )) {
                return {};
            }
            return png;
        });
        mRecordingEngine->attachPacketObserver();

        mReplaySession = std::make_shared<core::replay::PacketReplaySession>(*mRuntimePort);
        mReplaySession->setWorldPlatformId(2);
        mReplaySession->setLegacyReplayLoader(&AndroidReplayStore::loadLegacyReplay);
        mReplaySession->setSaveLayoutPreferencesCallback([]() { state::saveEditorLayoutPreferences(); });
        mReplaySession->sweepOrphanWorldsIfIdle();
        std::weak_ptr<std::atomic<bool>> const                 weakAlive   = mAlive;
        std::weak_ptr<core::replay::PacketReplaySession> const weakSession = mReplaySession;
        AndroidGameRuntime::instance().setWorldEntitiesProvider(
            [this, weakAlive, weakSession]() -> std::optional<std::vector<ports::WorldEntitySnapshot>> {
                auto const alive = weakAlive.lock();
                if (!alive || !alive->load(std::memory_order_acquire) || !mEnabled.load(std::memory_order_acquire)) {
                    return std::nullopt;
                }
                auto const session = weakSession.lock();
                if (!session || !session->isActive()) {
                    return std::nullopt;
                }
                return session->snapshotReplayWorldEntities();
            }
        );

        mEditorController = std::make_unique<state::EditorController>(*mEditorContext, *mReplaySession);

        std::error_code packEc;
        bool const      packPresent = std::filesystem::is_regular_file(
            mModDir / "resources" / "minecraft_resource_packs" / "playback-ui" / "manifest.json",
            packEc
        );
        mNativeUiPackPresent.store(packPresent, std::memory_order_release);

        NativeUiCallbacks uiCallbacks{};
        uiCallbacks.onOpenReplays = [this]() {
            if (mEditorContext) {
                state::EditorAction action{};
                action.type = state::EditorActionType::OpenReplayBrowser;
                mEditorContext->submit(std::move(action));
            }
        };
        uiCallbacks.onRecordToggle = [this]() {
            if (!mRecordingEngine) {
                return;
            }
            if (!mRecordingEngine->isRecording()) {
                (void)mRecordingEngine->startRecording();
            } else {
                (void)mRecordingEngine->togglePause();
            }
        };
        screen::setRecordDialogBackend(
            screen::RecordDialogBackend{
                .isReplayMode =
                    [this, weakAlive]() {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return true;
                        return !mReplaySession || mReplaySession->isActive()
                            || mReplaySession->isReplayWorldTransitioning();
                    },
                .isActive =
                    [this, weakAlive]() {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return false;
                        return mRecordingEngine && mRecordingEngine->isRecording();
                    },
                .hasPendingRecording =
                    [this, weakAlive]() {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return false;
                        return mRecordingEngine && mRecordingEngine->hasPendingRecording();
                    },
                .pendingRecordingName =
                    [this, weakAlive]() {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return std::string{};
                        return mRecordingEngine ? mRecordingEngine->pendingRecordingName() : std::string{};
                    },
                .savePendingRecording =
                    [this, weakAlive](std::string_view name) {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return false;
                        return mRecordingEngine && mRecordingEngine->savePendingRecording(name);
                    },
                .discard =
                    [this, weakAlive]() {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return;
                        if (mRecordingEngine) {
                            (void)mRecordingEngine->discard();
                        }
                    },
                .discardPendingRecording =
                    [this, weakAlive]() {
                        auto const alive = weakAlive.lock();
                        if (!alive || !alive->load(std::memory_order_acquire)) return;
                        if (mRecordingEngine) {
                            (void)mRecordingEngine->discardPendingRecording();
                        }
                    },
            }
        );

        uiCallbacks.onRecordFinish = [this]() {
            if (mRecordingEngine && mRecordingEngine->isRecording()) {
                if (mRecordingEngine->finishToPending()) {
                    screen::openRecordDialog(screen::RecordDialog::SaveName);
                }
            }
        };
        uiCallbacks.onRecordCancel = [this]() {
            if (mRecordingEngine && mRecordingEngine->isRecording()) {
                screen::openRecordDialog(screen::RecordDialog::ConfirmCancel);
            }
        };
        uiCallbacks.querySnapshot = [this]() -> NativeUiSnapshot {
            NativeUiSnapshot snap{};
            bool const       exportingNow         = mExportingActive.load(std::memory_order_acquire);
            bool const       replayOrExportActive = !mReplaySession || !mRecordingEngine || mReplaySession->isActive()
                                           || mReplaySession->isReplayWorldTransitioning() || exportingNow;
            snap.recordState = core::ui::computeRecordUiState(
                replayOrExportActive,
                mRecordingEngine ? mRecordingEngine->isRecording() : false,
                mRecordingEngine ? mRecordingEngine->isPaused() : false
            );

            switch (screen::recordingIndicatorPosition()) {
            case configuration::RecordingIndicatorPosition::Hidden:
                snap.indicatorPos = NativeIndicatorPos::Hidden;
                break;
            case configuration::RecordingIndicatorPosition::TopLeft:
                snap.indicatorPos = NativeIndicatorPos::TopLeft;
                break;
            case configuration::RecordingIndicatorPosition::TopRight:
            default:
                snap.indicatorPos = NativeIndicatorPos::TopRight;
                break;
            }

            snap.recordedTicks    = mRecordingEngine ? mRecordingEngine->recordedTicks() : 0;
            snap.statusText       = (snap.recordState == NativeRecordUiState::Paused)
                                      ? localizedHudLabel("playback.recordControls.paused", "Paused")
                                      : localizedHudLabel("playback.recordControls.recording", "Recording");
            snap.timeText         = core::ui::formatRecordedDuration(snap.recordedTicks);
            snap.wholeHudHidden   = exportingNow || visuals::isWholeHudHiddenNow();
            snap.chatHidden       = visuals::isHudElementHiddenNow(visuals::HudElement::Chat);
            snap.bossBarHidden    = visuals::isHudElementHiddenNow(visuals::HudElement::BossBar);
            snap.titleHidden      = visuals::isHudElementHiddenNow(visuals::HudElement::Title);
            snap.scoreboardHidden = visuals::isHudElementHiddenNow(visuals::HudElement::Scoreboard);
            snap.actionBarHidden  = visuals::isHudElementHiddenNow(visuals::HudElement::ActionBar);
            return snap;
        };
        AndroidGameRuntime::instance().setNativeUiCallbacks(std::move(uiCallbacks));

        AndroidGameRuntime::instance().setTickCallback([this](int tickDelta, uint32_t packetsDelta) {
            if (mRecordingEngine) {
                mRecordingEngine->onGameTick(tickDelta, packetsDelta);
            }
        });
        AndroidGameRuntime::instance().setWorldExitCallback([this]() {
            if (mRecordingEngine) {
                mRecordingEngine->onWorldExited();
            }
        });

        mLastRenderFrame = std::chrono::steady_clock::now();
        mStudioPill      = {};
        mHadCameraActive.store(false, std::memory_order_release);

        AndroidEglOverlay::instance().setFrameRenderCallback([this](int surfaceW, int surfaceH, float dpiScale) {
            onRenderFrame(surfaceW, surfaceH, dpiScale);
        });

        auto const   st          = AndroidGameRuntime::instance().status();
        size_t const replayCount = io::ReplayLibrary::loadReplays().size();
        ports::logInfo(
            "PLAYBACK_ANDROID_READY mod_dir={} anchors_resolved={} update_hooked={} level_tick_hooked={} "
            "packet_hooked={} msc_tick_hooked={} server_subtick_hooked={} create_packet_hooked={} "
            "world_launch_ready={} egl_hooked={} input_installed={} native_ui_hooked={} native_ui_pack={} "
            "major_line={} build_id={} anchor_ms={:.2f} replays={}",
            core::util::pathToUtf8(mModDir),
            st.anchorsResolved ? "true" : "false",
            st.updateHooked ? "true" : "false",
            st.levelTickHooked ? "true" : "false",
            st.packetHooked ? "true" : "false",
            st.mscTickHooked ? "true" : "false",
            st.serverSubTickHooked ? "true" : "false",
            st.createPacketHooked ? "true" : "false",
            st.worldLaunchReady ? "true" : "false",
            eglHooked ? "true" : "false",
            AndroidInputBridge::instance().isInstalled() ? "true" : "false",
            st.nativeUiHooked ? "true" : "false",
            packPresent ? "true" : "false",
            st.majorLine.empty() ? "unknown" : st.majorLine,
            st.buildIdHex.empty() ? "unknown" : st.buildIdHex,
            st.anchorResolveMs,
            replayCount
        );
        return runtimeOk || eglHooked;
    }

    bool disable(pl::mod::ModContext& ctx) {
        (void)ctx;
        mEnabled.store(false, std::memory_order_release);
        if (mAlive) {
            mAlive->store(false, std::memory_order_release);
            mAlive.reset();
        }
        mNativeUiPackPresent.store(false, std::memory_order_release);
        mExportingActive.store(false, std::memory_order_release);

        AndroidEglOverlay::instance().setFrameRenderCallback({});
        AndroidGameRuntime::instance().setTickCallback({});
        AndroidGameRuntime::instance().setPacketRecordCallback({});
        AndroidGameRuntime::instance().setWorldExitCallback({});
        AndroidGameRuntime::instance().setWorldEntitiesProvider({});
        AndroidGameRuntime::instance().setNativeUiCallbacks({});
        AndroidGameRuntime::instance().setRecordingPacketsActive(false);
        AndroidGameRuntime::instance().setReplayIsolation(false, false, false);
        screen::resetRecordDialogBackend();
        if (mReplaySession) {
            mReplaySession->requestStop();
        }
        if (mRecordingEngine) {
            mRecordingEngine->onWorldExited();
            mRecordingEngine->detachPacketObserver();
        }
        if (mEditorController) {
            mEditorController->reset();
        }
        AndroidGameRuntime::instance().clearCameraOverride();
        AndroidGameRuntime::instance().setForceHideHud(false);

        AndroidEglOverlay::instance().uninstallHook();
        AndroidInputBridge::instance().uninstall();
        AndroidGameRuntime::instance().shutdown();
        AndroidGameRuntime::instance().waitForActiveDetours(1000);

        // Destroy controller before replay session and runtime port so CameraTimelineRegistry never holds a dangling
        // session ref.
        mEditorController.reset();
        if (mEditorContext) {
            mEditorContext->reset();
            mEditorContext.reset();
        }
        mReplaySession.reset();
        mRecordingEngine.reset();
        mRuntimePort.reset();
        mRenderThreadIdHash.store(0, std::memory_order_release);
        mThumbnailRequestedForRecording = false;

        if (mHost) {
            (void)mHost->saveConfig();
        }
        return true;
    }

    bool unload(pl::mod::ModContext& ctx) {
        (void)disable(ctx);
        if (mHost && ports::tryPlatformHost() == mHost.get()) {
            ports::setPlatformHost(nullptr);
        }
        ports::setZipArchive(nullptr);
        mZipArchive.reset();
        mHost.reset();
        return true;
    }

private:
    void onRenderFrame(int surfaceW, int surfaceH, float dpiScale) {
        mRenderThreadIdHash.store(std::hash<std::thread::id>{}(std::this_thread::get_id()), std::memory_order_release);

        auto const  now  = std::chrono::steady_clock::now();
        float const dt   = std::clamp(std::chrono::duration<float>(now - mLastRenderFrame).count(), 0.0f, 0.25f);
        mLastRenderFrame = now;

        if (!mRuntimePort || !mRecordingEngine || !mReplaySession || !mEditorController || !mEditorContext) {
            return;
        }

        mReplaySession->tickFrame(dt);
        bool const replaySuppressesCapture = mReplaySession->isActive() || mReplaySession->isReplayWorldTransitioning();
        mRecordingEngine->syncPassiveCapture(
            mRuntimePort->isInWorld() || mRuntimePort->isInServer(),
            replaySuppressesCapture
        );

        bool const recordingNow = mRecordingEngine->isRecording();
        if (!recordingNow) {
            mThumbnailRequestedForRecording = false;
        } else if (!mThumbnailRequestedForRecording && !mRecordingEngine->isPaused()
                   && mRecordingEngine->recordedTicks() >= 10) {
            AndroidEglOverlay::instance().requestReplayThumbnailCapture();
            mThumbnailRequestedForRecording = true;
        }

        bool const hudVisible = !mReplaySession->isReplayWorldTransitioning() && mReplaySession->isReplayWorldReady();
        mEditorController->tick(hudVisible);

        auto const state = mEditorContext->snapshot();
        setHudContextActiveFromState(state);

        bool const transitioning = mReplaySession->isReplayWorldTransitioning();
        bool const exportingNow  = exporting::isExportActive(state.exportStatus.state);
        mExportingActive.store(exportingNow, std::memory_order_release);
        bool const cameraNow = (!transitioning && state.editorVisible) || exportingNow;
        if (!cameraNow && mHadCameraActive.exchange(false, std::memory_order_acq_rel)) {
            AndroidGameRuntime::instance().clearCameraOverride();
        } else if (cameraNow) {
            mHadCameraActive.store(true, std::memory_order_release);
        }

        screen::tickRecordDialogs();
        bool const browserOpen  = !transitioning && state.browser.visible;
        bool const editorOpen   = !transitioning && state.editorVisible;
        bool const recordDialog = !transitioning && screen::isRecordDialogVisible();
        bool const uiActive     = browserOpen || editorOpen || recordDialog;

        auto&      editorUi         = editor::ui::ReplayEditor::getInstance();
        bool const editorFullscreen = editorOpen && editorUi.isViewportMaximized();
        bool const suppressPreview  = editorFullscreen && !editorUi.isAutoPreviewEnabled();
        mReplaySession->setFullscreenNativeControl(editorFullscreen, suppressPreview);

        bool const hideNativeHud = (editorOpen && !editorFullscreen) || exportingNow;
        AndroidGameRuntime::instance().setForceHideHud(hideNativeHud);

        editor::input::setUiVisible(uiActive && !editorFullscreen);
        AndroidInputBridge::instance().setOverlayConsumeAll(uiActive && !editorFullscreen);

        auto const secondaryLook = AndroidInputBridge::instance().consumeSecondaryLookDelta();
        if (!transitioning && editorOpen && !editorFullscreen && mReplaySession->isActive()
            && !mReplaySession->isFollowingRecordedPlayer()
            && (std::abs(secondaryLook.dx) > 1e-4f || std::abs(secondaryLook.dy) > 1e-4f)) {
            float const degPerPx = core::camera::touchLookDegreesPerPixel(dpiScale);
            mReplaySession
                ->adjustFreeCamera(0.0f, 0.0f, 0.0f, secondaryLook.dx * degPerPx, secondaryLook.dy * degPerPx);
        }

        auto const clearViewportLook = []() {
            AndroidInputBridge::instance().setViewportLookRect(0.0f, 0.0f, 0.0f, 0.0f);
            AndroidInputBridge::instance().setSecondaryLookExclusionRects({});
        };

        auto submit = [this](state::EditorAction action) { mEditorContext->submit(std::move(action)); };

        if (transitioning) {
            AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
            clearViewportLook();
            drawReplayWorldTransitionToast(surfaceW, surfaceH, dpiScale, mReplaySession->replayWorldStatusBanner());
        } else if (browserOpen) {
            AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
            clearViewportLook();
            screen::select_replay::SelectReplayScreen::getInstance().draw(state.browser, submit);
        } else if (editorOpen) {
            if (editorFullscreen) {
                editorUi.draw(state, submit);
                AndroidInputBridge::instance().setOverlayConsumeAll(false);
                auto const fsBar = editorUi.viewportOverlayRect();
                if (fsBar.GetWidth() > 0.0f && fsBar.GetHeight() > 0.0f) {
                    AndroidInputBridge::instance()
                        .setHudPillRect(fsBar.min.x, fsBar.min.y, fsBar.max.x, fsBar.max.y, true);
                } else {
                    AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
                }
                clearViewportLook();
            } else {
                AndroidInputBridge::instance().setOverlayConsumeAll(true);
                AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
                editorUi.clearTouchCameraRigBounds();
                editorUi.draw(state, submit);
                auto const videoRect = editorUi.viewportVideoRect();
                auto const rigBounds = editorUi.lastTouchCameraRigBounds();
                bool const popupOpen =
                    ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || screen::isRecordDialogVisible();
                if (!mReplaySession->isActive() || mReplaySession->isFollowingRecordedPlayer() || popupOpen
                    || !rigBounds.valid || videoRect.GetWidth() <= 0.0f || videoRect.GetHeight() <= 0.0f) {
                    clearViewportLook();
                } else {
                    float minX = videoRect.min.x;
                    float minY = videoRect.min.y;
                    float maxX = videoRect.max.x;
                    float maxY = videoRect.max.y;

                    if (!rigBounds.safeViewportRect.empty()) {
                        minX = std::max(minX, rigBounds.safeViewportRect.x);
                        minY = std::max(minY, rigBounds.safeViewportRect.y);
                        maxX = std::min(maxX, rigBounds.safeViewportRect.right());
                        maxY = std::min(maxY, rigBounds.safeViewportRect.bottom());
                    }
                    if (rigBounds.layoutClass == core::ui::LayoutClass::Compact) {
                        if (!rigBounds.topChromeRect.empty()) {
                            minY = std::max(minY, rigBounds.topChromeRect.bottom());
                        }
                        if (!rigBounds.contextStripRect.empty()) {
                            maxY = std::min(maxY, rigBounds.contextStripRect.y);
                        }
                        if (!rigBounds.timelineRect.empty()) {
                            maxY = std::min(maxY, rigBounds.timelineRect.y);
                        }
                    }
                    if (!rigBounds.inspectorRect.empty() && rigBounds.inspectorRect.x > rigBounds.safeViewportRect.x) {
                        maxX = std::min(maxX, rigBounds.inspectorRect.x);
                    }

                    if (maxX > minX && maxY > minY) {
                        std::array<core::ui::RectF, 8> excludeRects{};
                        size_t                         excludeCount = 0;
                        auto const                     pushRect     = [&](core::ui::RectF const& r) {
                            if (!r.empty() && excludeCount < excludeRects.size()) {
                                excludeRects[excludeCount++] = r;
                            }
                        };
                        pushRect(rigBounds.topChromeRect);
                        pushRect(rigBounds.timelineRect);
                        pushRect(rigBounds.contextStripRect);
                        pushRect(rigBounds.inspectorRect);
                        pushRect(rigBounds.jogWheelRect);
                        pushRect(rigBounds.stickRect);
                        pushRect(rigBounds.stackRect);
                        if (auto const ovRect = editorUi.viewportOverlayRect();
                            ovRect.GetWidth() > 0.0f && ovRect.GetHeight() > 0.0f) {
                            pushRect({ovRect.min.x, ovRect.min.y, ovRect.GetWidth(), ovRect.GetHeight()});
                        }
                        AndroidInputBridge::instance().setViewportLookRect(minX, minY, maxX, maxY);
                        AndroidInputBridge::instance().setSecondaryLookExclusionRects(
                            std::span<core::ui::RectF const>{excludeRects.data(), excludeCount}
                        );
                    } else {
                        clearViewportLook();
                    }
                }
            }
        } else {
            clearViewportLook();
            bool const nativeUiActive = mNativeUiPackPresent.load(std::memory_order_acquire)
                                     && AndroidGameRuntime::instance().isNativeUiHooked();
            if (!nativeUiActive && !recordDialog && mStudioPillEnabled.load(std::memory_order_acquire)) {
                drawFloatingGlassPill(
                    surfaceW,
                    surfaceH,
                    dpiScale,
                    mRecordingEngine->isRecording(),
                    mRecordingEngine->recordedTicks(),
                    AndroidGameRuntime::instance().isInWorld(),
                    mStudioPill,
                    *mRecordingEngine,
                    *mReplaySession,
                    *mEditorController
                );
            } else {
                AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
            }
        }

        screen::drawRecordDialogs();
        if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || screen::isRecordDialogVisible()) {
            clearViewportLook();
        }
    }

    std::string                                        mModId;
    std::filesystem::path                              mModDir;
    std::unique_ptr<AndroidPlatformHost>               mHost;
    std::unique_ptr<common::LibzipArchive>             mZipArchive;
    std::unique_ptr<state::EditorContext>              mEditorContext;
    std::unique_ptr<AndroidGameRuntimePort>            mRuntimePort;
    std::unique_ptr<core::recording::RecordingEngine>  mRecordingEngine;
    std::shared_ptr<core::replay::PacketReplaySession> mReplaySession;
    std::unique_ptr<state::EditorController>           mEditorController;
    std::atomic<std::size_t>                           mRenderThreadIdHash{0};
    std::atomic<bool>                                  mEnabled{false};
    std::shared_ptr<std::atomic<bool>>                 mAlive;
    std::atomic<bool>                                  mStudioPillEnabled{true};
    std::atomic<bool>                                  mNativeUiPackPresent{false};
    std::atomic<bool>                                  mExportingActive{false};
    core::ui::FloatingPillState                        mStudioPill{};
    std::atomic<bool>                                  mHadCameraActive{false};
    bool                                               mThumbnailRequestedForRecording{false};
    std::chrono::steady_clock::time_point              mLastRenderFrame{};
};

} // namespace playback::platform::android

PL_REGISTER_MOD(
    playback::platform::android::PlaybackAndroidMod,
    playback::platform::android::PlaybackAndroidMod::instance()
)

#endif

#if defined(PLAYBACK_ANDROID_PRELOADER)

#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/configuration/Config.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/PacketReplaySession.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/io/ReplayLibrary.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/android/AndroidPlatformHost.h"
#include "playback/platform/common/LibzipArchive.h"
#include "playback/platform/common/StbImageCodec.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"
#include "playback/platform/android/runtime/AndroidReplayStore.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/screen/RecordDialogs.h"
#include "playback/screen/select_replay/SelectReplayScreen.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/EditorLayoutStore.h"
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

std::optional<keyframe::CameraRenderState> currentRendererCameraState() {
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

[[nodiscard]] constexpr size_t hudElementIndex(HudElement element) noexcept {
    return static_cast<size_t>(element);
}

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

std::atomic<RecordDialog> gActiveRecordDialog{RecordDialog::None};
std::atomic<configuration::RecordingIndicatorPosition> gIndicatorPos{
    configuration::RecordingIndicatorPosition::TopRight
};
std::atomic<configuration::RecordingIndicatorPosition> gLastVisibleIndicatorPos{
    configuration::RecordingIndicatorPosition::TopRight
};

} // namespace

void openRecordDialog(RecordDialog dialog) { gActiveRecordDialog.store(dialog, std::memory_order_release); }

bool isRecordDialogVisible() { return gActiveRecordDialog.load(std::memory_order_acquire) != RecordDialog::None; }

void drawRecordDialogs() {
    if (gActiveRecordDialog.load(std::memory_order_acquire) == RecordDialog::None) {
        return;
    }
    // Android recording currently saves directly on stop without a blocking modal.
    gActiveRecordDialog.store(RecordDialog::None, std::memory_order_release);
}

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

struct PillLayoutState {
    bool   collapsed{false};
    bool   userMoved{false};
    bool   hasAutoAnchor{false};
    bool   lastInWorld{false};
    bool   lastCollapsed{false};
    bool   lastRecording{false};
    int    lastSurfaceW{0};
    int    lastSurfaceH{0};
    ImVec2 lastWinPos{0.0f, 0.0f};
};

void drawFloatingGlassPill(
    int                                 surfaceW,
    int                                 surfaceH,
    float                               dpiScale,
    bool                                recording,
    int                                 recordedTicks,
    bool                                inWorld,
    PillLayoutState&                    pill,
    core::recording::RecordingEngine&   recordingEngine,
    core::replay::PacketReplaySession&  replaySession,
    state::EditorController&            controller
) {
    if (surfaceW <= 0 || surfaceH <= 0) {
        AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
        return;
    }

    float const scale   = std::max(1.0f, dpiScale);
    auto const  safe    = AndroidEglOverlay::instance().safeAreaInsets();
    float const padX    = (pill.collapsed ? 7.0f : 9.0f) * scale;
    float const padY    = 5.0f * scale;
    float const btnPadX = (pill.collapsed && !recording ? 8.0f : 10.0f) * scale;
    float const btnPadY = 5.5f * scale;
    float const itemGap = 6.0f * scale;

    std::string recLabel;
    if (recording) {
        int const totalSec = std::max(0, recordedTicks / 20);
        int const mins     = totalSec / 60;
        int const secs     = totalSec % 60;
        char      buf[48]{};
        std::snprintf(buf, sizeof(buf), "%s %02d:%02d", ICON_VIDEO, mins, secs);
        recLabel = buf;
    } else {
        recLabel = std::string(ICON_VIDEO) + " " + localizedHudLabel("android.hud.rec", "REC");
    }

    // Context-aware default placement when not manually dragged:
    // - On menus: top-center (symmetric above the title logo, clear of top-right Social button).
    // - In-world: top-right (clear sky, keeping Minecraft's top-center Emote/Chat/Pause buttons unblocked).
    bool const shouldAutoAnchor = !pill.userMoved
                               && (!pill.hasAutoAnchor || pill.lastInWorld != inWorld
                                   || pill.lastCollapsed != pill.collapsed || pill.lastRecording != recording
                                   || pill.lastSurfaceW != surfaceW || pill.lastSurfaceH != surfaceH);
    if (shouldAutoAnchor) {
        ImVec2 const anchorPos = inWorld
                                   ? ImVec2(static_cast<float>(surfaceW) - safe.right - 12.0f * scale, safe.top + 10.0f * scale)
                                   : ImVec2(static_cast<float>(surfaceW) * 0.5f, safe.top + 10.0f * scale);
        ImVec2 const anchorPivot = inWorld ? ImVec2(1.0f, 0.0f) : ImVec2(0.5f, 0.0f);
        ImGui::SetNextWindowPos(anchorPos, ImGuiCond_Always, anchorPivot);
        pill.hasAutoAnchor = true;
        pill.lastInWorld   = inWorld;
        pill.lastCollapsed = pill.collapsed;
        pill.lastRecording = recording;
        pill.lastSurfaceW  = surfaceW;
        pill.lastSurfaceH  = surfaceH;
    } else {
        ImGui::SetNextWindowPos(
            ImVec2(static_cast<float>(surfaceW) * 0.5f, safe.top + 10.0f * scale),
            ImGuiCond_FirstUseEver,
            ImVec2(0.5f, 0.0f)
        );
    }

    float const pulse = (inWorld && recording) ? (0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f)) : 0.0f;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(btnPadX, btnPadY));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(itemGap, itemGap));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 16.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(
        ImGuiCol_WindowBg,
        (inWorld && recording) ? IM_COL32(62, 18, 26, static_cast<int>(205 + 22 * pulse)) : IM_COL32(18, 22, 30, 206)
    );
    ImGui::PushStyleColor(
        ImGuiCol_Border,
        (inWorld && recording) ? IM_COL32(248, 92, 100, static_cast<int>(165 + 75 * pulse)) : IM_COL32(255, 255, 255, 68)
    );
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(255, 255, 255, 16));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(255, 255, 255, 34));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(255, 255, 255, 56));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(240, 244, 250, 255));

    constexpr ImGuiWindowFlags kPillFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                          | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                          | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
                                          | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_AlwaysAutoResize;

    if (ImGui::Begin("##playback_android_pill", nullptr, kPillFlags)) {
        if (pill.collapsed) {
            static bool   sChipDragging = false;
            static ImVec2 sChipDragOrigin{};

            std::string const chipLabel = (inWorld && recording)
                                            ? (recLabel + "##expand_pill")
                                            : (std::string(inWorld ? ICON_PLAY : ICON_FOLDER_OPEN) + "##expand_pill");
            if (inWorld && recording) {
                ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(220, 56, 68, static_cast<int>(195 + 45 * pulse)));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(238, 72, 84, 240));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(192, 42, 54, 245));
            }
            bool const chipClicked = ImGui::Button(chipLabel.c_str());
            if (inWorld && recording) {
                ImGui::PopStyleColor(3);
            }
            if (ImGui::IsItemActivated()) {
                sChipDragging   = false;
                sChipDragOrigin = ImGui::GetWindowPos();
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                ImVec2 const dragDelta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
                float const  slop      = 6.0f * scale;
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
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 110));
            ImGui::TextUnformatted(ICON_DRAG);
            ImGui::PopStyleColor();
            ImGui::SameLine();

            std::string const replaysLabel =
                std::string(ICON_FOLDER_OPEN) + " " + localizedHudLabel("android.hud.replays", "Replays");
            if (ImGui::Button(replaysLabel.c_str())) {
                controller.openBrowser();
            }
            ImGui::SameLine();

            if (inWorld) {
                std::string const editorLabel =
                    std::string(ICON_PLAY) + " " + localizedHudLabel("android.hud.editor", "Editor");
                ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(52, 130, 246, 175));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(72, 148, 255, 210));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(42, 114, 224, 235));
                if (ImGui::Button(editorLabel.c_str())) {
                    controller.closeBrowser();
                    replaySession.enterLiveSession();
                }
                ImGui::PopStyleColor(3);
                ImGui::SameLine();

                ImGui::PushStyleColor(
                    ImGuiCol_Button,
                    recording ? IM_COL32(220, 56, 68, static_cast<int>(195 + 45 * pulse)) : IM_COL32(190, 52, 62, 145)
                );
                ImGui::PushStyleColor(
                    ImGuiCol_ButtonHovered,
                    recording ? IM_COL32(238, 72, 84, 240) : IM_COL32(214, 64, 76, 190)
                );
                ImGui::PushStyleColor(
                    ImGuiCol_ButtonActive,
                    recording ? IM_COL32(192, 42, 54, 245) : IM_COL32(172, 42, 52, 220)
                );
                if (ImGui::Button(recLabel.c_str())) {
                    if (recording) {
                        (void)recordingEngine.stopAndSave();
                    } else {
                        (void)recordingEngine.startRecording();
                    }
                }
                ImGui::PopStyleColor(3);
                ImGui::SameLine();
            }

            std::string const collapseLabel = std::string(ICON_CHEVRONS_LEFT) + "##collapse_pill";
            ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(255, 255, 255, 12));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(255, 255, 255, 30));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(255, 255, 255, 50));
            if (ImGui::Button(collapseLabel.c_str())) {
                pill.collapsed = true;
            }
            ImGui::PopStyleColor(3);
        }

        ImVec2       winPos   = ImGui::GetWindowPos();
        ImVec2 const winSize  = ImGui::GetWindowSize();
        float const  margin   = 8.0f * scale;
        float const  minX     = safe.left + margin;
        float const  minY     = safe.top + margin;
        float const  maxX     = std::max(minX, static_cast<float>(surfaceW) - safe.right - winSize.x - margin);
        float const  maxY     = std::max(minY, static_cast<float>(surfaceH) - safe.bottom - winSize.y - margin);
        float const  clampedX = std::clamp(winPos.x, minX, maxX);
        float const  clampedY = std::clamp(winPos.y, minY, maxY);
        if (std::abs(clampedX - winPos.x) > 0.5f || std::abs(clampedY - winPos.y) > 0.5f) {
            winPos = ImVec2(clampedX, clampedY);
            ImGui::SetWindowPos(winPos, ImGuiCond_Always);
        }
        if (!shouldAutoAnchor && !pill.userMoved && ImGui::IsMouseDown(ImGuiMouseButton_Left)
            && (std::abs(winPos.x - pill.lastWinPos.x) > 2.0f || std::abs(winPos.y - pill.lastWinPos.y) > 2.0f)) {
            pill.userMoved = true;
        }
        pill.lastWinPos = winPos;

        AndroidInputBridge::instance().setHudPillRect(
            winPos.x,
            winPos.y,
            winPos.x + winSize.x,
            winPos.y + winSize.y,
            true
        );
    } else {
        AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
    }
    ImGui::End();

    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(6);
}

void drawReplayWorldTransitionToast(
    int                surfaceW,
    int                surfaceH,
    float              dpiScale,
    std::string const& banner
) {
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

    constexpr ImGuiWindowFlags kToastFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                           | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
                                           | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse
                                           | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                           | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs;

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
            bool                 gotFrame = AndroidEglOverlay::instance().consumeCapturedReplayThumbnailRgba(
                rgba,
                w,
                h,
                onRenderThread ? 0 : 400
            );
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

        mReplaySession = std::make_unique<core::replay::PacketReplaySession>(*mRuntimePort);
        mReplaySession->setWorldPlatformId(2);
        mReplaySession->setLegacyReplayLoader(&AndroidReplayStore::loadLegacyReplay);
        mReplaySession->setSaveLayoutPreferencesCallback([]() { state::saveEditorLayoutPreferences(); });
        mReplaySession->sweepOrphanWorldsIfIdle();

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
        uiCallbacks.onRecordFinish = [this]() {
            if (mRecordingEngine && mRecordingEngine->isRecording()) {
                (void)mRecordingEngine->stopAndSave();
            }
        };
        uiCallbacks.onRecordCancel = [this]() {
            if (mRecordingEngine && mRecordingEngine->isRecording()) {
                (void)mRecordingEngine->discard();
            }
        };
        uiCallbacks.querySnapshot = [this]() -> NativeUiSnapshot {
            NativeUiSnapshot snap{};
            bool const       exportingNow = mExportingActive.load(std::memory_order_acquire);
            bool const       replayOrExportActive = !mReplaySession || !mRecordingEngine
                                                   || mReplaySession->isActive()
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

            snap.recordedTicks = mRecordingEngine ? mRecordingEngine->recordedTicks() : 0;
            snap.statusText    = (snap.recordState == NativeRecordUiState::Paused)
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
        mNativeUiPackPresent.store(false, std::memory_order_release);
        mExportingActive.store(false, std::memory_order_release);

        AndroidEglOverlay::instance().setFrameRenderCallback({});
        AndroidGameRuntime::instance().setTickCallback({});
        AndroidGameRuntime::instance().setPacketRecordCallback({});
        AndroidGameRuntime::instance().setNativeUiCallbacks({});
        AndroidGameRuntime::instance().setRecordingPacketsActive(false);
        AndroidGameRuntime::instance().setReplayIsolation(false, false, false);
        if (mReplaySession) {
            mReplaySession->requestStop();
        }
        if (mRecordingEngine) {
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

        // Destroy controller before replay session and runtime port so CameraTimelineRegistry never holds a dangling session ref.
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
        mRenderThreadIdHash.store(
            std::hash<std::thread::id>{}(std::this_thread::get_id()),
            std::memory_order_release
        );

        auto const  now = std::chrono::steady_clock::now();
        float const dt  = std::clamp(std::chrono::duration<float>(now - mLastRenderFrame).count(), 0.0f, 0.25f);
        mLastRenderFrame = now;

        if (!mRuntimePort || !mRecordingEngine || !mReplaySession || !mEditorController || !mEditorContext) {
            return;
        }

        mReplaySession->tickFrame(dt);
        bool const replaySuppressesCapture =
            mReplaySession->isActive() || mReplaySession->isReplayWorldTransitioning();
        mRecordingEngine->syncPassiveCapture(
            mRuntimePort->isInWorld() || mRuntimePort->isInServer(),
            replaySuppressesCapture
        );

        bool const recordingNow = mRecordingEngine->isRecording();
        if (!recordingNow) {
            mThumbnailRequestedForRecording = false;
        } else if (
            !mThumbnailRequestedForRecording && !mRecordingEngine->isPaused()
            && mRecordingEngine->recordedTicks() >= 10
        ) {
            AndroidEglOverlay::instance().requestReplayThumbnailCapture();
            mThumbnailRequestedForRecording = true;
        }

        bool const hudVisible =
            !mReplaySession->isReplayWorldTransitioning() && mReplaySession->isReplayWorldReady();
        mEditorController->tick(hudVisible);

        auto const state = mEditorContext->snapshot();
        setHudContextActiveFromState(state);

        bool const transitioning = mReplaySession->isReplayWorldTransitioning();
        bool const exportingNow  = exporting::isExportActive(state.exportStatus.state);
        mExportingActive.store(exportingNow, std::memory_order_release);
        bool const cameraNow     = (!transitioning && state.editorVisible) || exportingNow;
        if (!cameraNow && mHadCameraActive.exchange(false, std::memory_order_acq_rel)) {
            AndroidGameRuntime::instance().clearCameraOverride();
        } else if (cameraNow) {
            mHadCameraActive.store(true, std::memory_order_release);
        }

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

        auto submit = [this](state::EditorAction action) { mEditorContext->submit(std::move(action)); };

        if (transitioning) {
            AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
            AndroidInputBridge::instance().setViewportLookRect(0.0f, 0.0f, 0.0f, 0.0f);
            drawReplayWorldTransitionToast(surfaceW, surfaceH, dpiScale, mReplaySession->replayWorldStatusBanner());
        } else if (browserOpen) {
            AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
            AndroidInputBridge::instance().setViewportLookRect(0.0f, 0.0f, 0.0f, 0.0f);
            screen::select_replay::SelectReplayScreen::getInstance().draw(state.browser, submit);
        } else if (editorOpen) {
            if (editorFullscreen) {
                editorUi.draw(state, submit);
                AndroidInputBridge::instance().setOverlayConsumeAll(false);
                auto const fsBar = editorUi.viewportOverlayRect();
                if (fsBar.GetWidth() > 0.0f && fsBar.GetHeight() > 0.0f) {
                    AndroidInputBridge::instance().setHudPillRect(
                        fsBar.min.x,
                        fsBar.min.y,
                        fsBar.max.x,
                        fsBar.max.y,
                        true
                    );
                } else {
                    AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
                }
                AndroidInputBridge::instance().setViewportLookRect(0.0f, 0.0f, 0.0f, 0.0f);
            } else {
                AndroidInputBridge::instance().setOverlayConsumeAll(true);
                AndroidInputBridge::instance().setHudPillRect(0.0f, 0.0f, 0.0f, 0.0f, false);
                editorUi.draw(state, submit);
                auto const videoRect = editorUi.viewportVideoRect();
                if (videoRect.GetWidth() > 0.0f && videoRect.GetHeight() > 0.0f) {
                    AndroidInputBridge::instance().setViewportLookRect(
                        videoRect.min.x,
                        videoRect.min.y,
                        videoRect.max.x,
                        videoRect.max.y
                    );
                } else {
                    AndroidInputBridge::instance().setViewportLookRect(0.0f, 0.0f, 0.0f, 0.0f);
                }
            }
        } else {
            AndroidInputBridge::instance().setViewportLookRect(0.0f, 0.0f, 0.0f, 0.0f);
            bool const nativeUiActive =
                mNativeUiPackPresent.load(std::memory_order_acquire) && AndroidGameRuntime::instance().isNativeUiHooked();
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
    }

    std::string                                        mModId;
    std::filesystem::path                              mModDir;
    std::unique_ptr<AndroidPlatformHost>               mHost;
    std::unique_ptr<common::LibzipArchive>             mZipArchive;
    std::unique_ptr<state::EditorContext>              mEditorContext;
    std::unique_ptr<AndroidGameRuntimePort>            mRuntimePort;
    std::unique_ptr<core::recording::RecordingEngine>  mRecordingEngine;
    std::unique_ptr<core::replay::PacketReplaySession> mReplaySession;
    std::unique_ptr<state::EditorController>           mEditorController;
    std::atomic<std::size_t>                           mRenderThreadIdHash{0};
    std::atomic<bool>                            mEnabled{false};
    std::atomic<bool>                            mStudioPillEnabled{true};
    std::atomic<bool>                            mNativeUiPackPresent{false};
    std::atomic<bool>                            mExportingActive{false};
    PillLayoutState                              mStudioPill{};
    std::atomic<bool>                            mHadCameraActive{false};
    bool                                         mThumbnailRequestedForRecording{false};
    std::chrono::steady_clock::time_point        mLastRenderFrame{};
};

} // namespace playback::platform::android

PL_REGISTER_MOD(
    playback::platform::android::PlaybackAndroidMod,
    playback::platform::android::PlaybackAndroidMod::instance()
)

#endif

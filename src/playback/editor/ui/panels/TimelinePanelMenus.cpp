#include "TimelinePanel.h"
#include "TimelinePanelInternal.h"

#include "playback/editor/input/KeyMap.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/TimelineNavigation.h"

#include "playback/core/i18n/I18n.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <ranges>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace timeline_detail;

namespace {
std::string trimWhitespace(std::string value) {
    auto const first = value.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

bool canResetCameraTrackClips(state::editing::model::CameraEntity const& camera, int totalTicks) {
    bool const isFullRangeDefault = camera.clips.size() == 1 && camera.clips[0].inTick == 0
                                 && camera.clips[0].outTick == totalTicks && camera.clips[0].exportEnabled;
    return !camera.locked && totalTicks > 0 && !isFullRangeDefault
        && std::ranges::none_of(camera.clips, &state::editing::model::Clip::locked);
}

} // namespace

void TimelinePanel::drawContextMenus(EditorFrameContext const& ctx) {
    auto const project            = ctx.state.project;
    using CameraInterpolationType = state::editing::model::CameraInterpolationType;

    if (widgets::beginAnchoredPopup("##timeline-keyframe-menu")) {
        state::editing::model::CameraEntity const* camera = nullptr;
        if (project) {
            auto const found =
                std::ranges::find(project->cameras, mKeyframeMenuCameraId, &state::editing::model::CameraEntity::id);
            if (found != project->cameras.end()) camera = &*found;
        }
        auto const key = [&]() -> state::editing::model::CameraKeyframe const* {
            if (!camera) return nullptr;
            auto const found = camera->keysByTick.find(mKeyframeMenuTick);
            return found == camera->keysByTick.end() ? nullptr : &found->second;
        }();
        if (!camera || !key) {
            ImGui::CloseCurrentPopup();
        } else {
            // Right-clicking a key inside a multi-selection edits the whole set.
            bool const group    = mKeyframeMenuGroup && ctx.selection.keyframeCount() > 1;
            bool const editable = group || !camera->locked;
            if (group) {
                ImGui::TextDisabled(
                    "%s",
                    "playback.refactorEditor.details.keyframesSelected"_tr(ctx.selection.keyframeCount()).c_str()
                );
                ImGui::Separator();
            }
            using CameraKeyframeMode = state::editing::model::CameraKeyframeMode;
            auto const setLensMode   = [&](char const* label, CameraKeyframeMode mode) {
                if (ImGui::MenuItem(label, nullptr, !group && key->mode == mode, editable)) {
                    EditorAction action{group ? EditorActionType::SetKeyframesMode : EditorActionType::SetKeyframeMode};
                    action.id   = camera->id;
                    action.tick = mKeyframeMenuTick;
                    action.kind = static_cast<int>(mode);
                    if (group) action.keyframeRefs = selectedKeyframeRefs(ctx);
                    ctx.submitAction(std::move(action));
                }
            };
            if (ImGui::BeginMenu("playback.refactorEditor.details.lensMode"_tr().c_str(), editable)) {
                setLensMode(
                    "playback.refactorEditor.details.lensModeType.interpolated"_tr().c_str(),
                    CameraKeyframeMode::Interpolated
                );
                setLensMode(
                    "playback.refactorEditor.details.lensModeType.firstPerson"_tr().c_str(),
                    CameraKeyframeMode::FirstPerson
                );
                setLensMode(
                    "playback.refactorEditor.details.lensModeType.thirdPerson"_tr().c_str(),
                    CameraKeyframeMode::ThirdPerson
                );
                ImGui::EndMenu();
            }
            auto const setInterpolation = [&](char const* label, CameraInterpolationType type) {
                if (ImGui::MenuItem(label, nullptr, !group && key->interpolationType == type, editable)) {
                    EditorAction action{
                        group ? EditorActionType::SetKeyframesInterpolation : EditorActionType::SetKeyframeInterpolation
                    };
                    action.id   = camera->id;
                    action.tick = mKeyframeMenuTick;
                    action.kind = static_cast<int>(type);
                    if (group) action.keyframeRefs = selectedKeyframeRefs(ctx);
                    ctx.submitAction(std::move(action));
                }
            };
            bool const keyIsEvaluator = key->mode == CameraKeyframeMode::Interpolated
                                     || (key->mode == CameraKeyframeMode::ThirdPerson && key->thirdPersonCustom);
            bool const interpEnabled = editable && (group || keyIsEvaluator);
            if (ImGui::BeginMenu("playback.refactorEditor.details.interpolation"_tr().c_str(), interpEnabled)) {
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.smooth"_tr().c_str(),
                    CameraInterpolationType::Smooth
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.linear"_tr().c_str(),
                    CameraInterpolationType::Linear
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.hold"_tr().c_str(),
                    CameraInterpolationType::Hold
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeIn"_tr().c_str(),
                    CameraInterpolationType::EaseIn
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeOut"_tr().c_str(),
                    CameraInterpolationType::EaseOut
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeInOut"_tr().c_str(),
                    CameraInterpolationType::EaseInOut
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.hermite"_tr().c_str(),
                    CameraInterpolationType::Hermite
                );
                setInterpolation(
                    "playback.refactorEditor.details.interpolationType.cubicBezier"_tr().c_str(),
                    CameraInterpolationType::CubicBezier
                );
                ImGui::EndMenu();
            }
            {
                bool allIgnore = !group && key->ignoreClipSpeed;
                if (group) {
                    auto const& selectedKeys = ctx.selection.keyframes();
                    allIgnore = !selectedKeys.empty() && std::ranges::all_of(selectedKeys, [&](auto const& ref) {
                        auto const cam =
                            std::ranges::find(project->cameras, ref.trackId, &state::editing::model::CameraEntity::id);
                        if (cam == project->cameras.end()) return false;
                        auto const it = cam->keysByTick.find(ref.tick);
                        return it != cam->keysByTick.end() && it->second.ignoreClipSpeed;
                    });
                }
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.ignoreClipSpeed"_tr().c_str(),
                        nullptr,
                        allIgnore,
                        editable && (group || keyIsEvaluator)
                    )) {
                    EditorAction action{
                        group ? EditorActionType::SetKeyframesIgnoreClipSpeed
                              : EditorActionType::SetKeyframeIgnoreClipSpeed
                    };
                    action.id    = camera->id;
                    action.tick  = mKeyframeMenuTick;
                    action.value = !allIgnore;
                    if (group) action.keyframeRefs = selectedKeyframeRefs(ctx);
                    ctx.submitAction(std::move(action));
                }
            }
            if (ImGui::MenuItem(
                    group ? "playback.refactorEditor.timeline.copyKeyframes"_tr(ctx.selection.keyframeCount()).c_str()
                          : "playback.refactorEditor.timeline.copyKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::Copy).c_str()
                )) {
                if (group) copySelection(ctx);
                else
                    mKeyframeClipboard = {
                        ClipboardKey{camera->id, 0, *key}
                    };
            }

            ImGui::SetNextItemWidth(96.0f * metrics::scale());
            ImGui::BeginDisabled(!editable || group);
            ImGui::InputInt("##timeline-keyframe-tick", &mKeyframeMenuTickEdit, 0, 0);
            bool const tickCommitted = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", "playback.refactorEditor.timeline.setTick"_tr().c_str());
            if (editable && tickCommitted) {
                int const next = std::clamp(mKeyframeMenuTickEdit, 0, ctx.state.totalTicks);
                if (next != mKeyframeMenuTick && !camera->keysByTick.contains(next)) {
                    EditorAction action{EditorActionType::MoveCameraKeyframe};
                    action.id            = camera->id;
                    action.tick          = mKeyframeMenuTick;
                    action.secondaryTick = next;
                    ctx.submitAction(std::move(action));
                    ctx.selection.select(state::editing::model::SelectedKeyframe{camera->id, next});
                    mKeyframeMenuTick     = next;
                    mKeyframeMenuTickEdit = next;
                } else {
                    mKeyframeMenuTickEdit = mKeyframeMenuTick;
                }
            }

            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str()))
                seekTo(ctx, mKeyframeMenuTick);
            if (!group
                && ImGui::MenuItem(
                    "playback.refactorEditor.timeline.captureKeyframe"_tr().c_str(),
                    nullptr,
                    false,
                    ctx.state.replayVisible && !camera->locked && keyIsEvaluator
                )) {
                EditorAction action{EditorActionType::CaptureKeyframeFromView};
                action.id   = camera->id;
                action.tick = mKeyframeMenuTick;
                ctx.submitAction(std::move(action));
            }
            // Apply: the free camera jumps to this keyframe's pose without touching the track.
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.applyKeyframe"_tr().c_str(),
                    nullptr,
                    false,
                    ctx.state.replayVisible && keyIsEvaluator
                )) {
                ctx.selection.clear();
                EditorAction action{EditorActionType::MoveViewToKeyframe};
                action.id   = camera->id;
                action.tick = mKeyframeMenuTick;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.previewCamera"_tr().c_str(),
                    nullptr,
                    false,
                    state::editing::model::isCameraRenderable(*camera)
                )) {
                EditorAction action{EditorActionType::SetPreviewCamera};
                action.id = camera->id;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    group ? "playback.refactorEditor.details.deleteKeyframes"_tr(ctx.selection.keyframeCount()).c_str()
                          : "playback.refactorEditor.details.deleteKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                if (group) {
                    deleteSelection(ctx);
                } else {
                    EditorAction action{EditorActionType::DeleteCameraKeyframe};
                    action.id   = camera->id;
                    action.tick = mKeyframeMenuTick;
                    ctx.submitAction(std::move(action));
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    auto const drawAddAndPasteKeyframeItems = [&](state::editing::model::CameraEntity const& camera, int tick) {
        bool const editable = !camera.locked;
        bool const occupied = camera.keysByTick.contains(tick);
        if (ImGui::MenuItem(
                (occupied ? "playback.refactorEditor.timeline.overwriteKeyframeHere"_tr()
                          : "playback.refactorEditor.timeline.addKeyframeHere"_tr())
                    .c_str(),
                nullptr,
                false,
                editable
            )) {
            EditorAction action{EditorActionType::AddCameraKeyframe};
            action.id   = camera.id;
            action.tick = tick;
            ctx.submitAction(std::move(action));
            queueCameraKeyframeSelection(camera.id, tick);
            ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
        }
        if (ImGui::MenuItem(
                mKeyframeClipboard.size() > 1
                    ? "playback.refactorEditor.timeline.pasteKeyframes"_tr(mKeyframeClipboard.size()).c_str()
                    : "playback.refactorEditor.timeline.pasteKeyframe"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::Paste).c_str(),
                false,
                editable && !mKeyframeClipboard.empty()
            )) {
            pasteKeyframes(ctx, tick, camera.id);
        }
    };

    if (widgets::beginAnchoredPopup("##timeline-lane-menu")) {
        state::editing::model::CameraEntity const* camera = nullptr;
        if (project) {
            auto const found =
                std::ranges::find(project->cameras, mLaneMenuCameraId, &state::editing::model::CameraEntity::id);
            if (found != project->cameras.end()) camera = &*found;
        }
        if (!camera) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  total    = ctx.state.totalTicks;
            bool const editable = !camera->locked;
            drawAddAndPasteKeyframeItems(*camera, mLaneMenuTick);
            ImGui::Separator();
            int const inTick       = std::clamp(mLaneMenuTick, 0, std::max(0, total - 1));
            int       nextIn       = total;
            bool      clipOccupied = false;
            for (auto const& c : camera->clips) {
                if (c.inTick <= inTick && inTick < c.outTick) clipOccupied = true;
                if (c.inTick > inTick) nextIn = std::min(nextIn, c.inTick);
            }
            int const  outTick    = std::min(nextIn, inTick + kTicksPerSecond * 5);
            bool const canAddClip = editable && total > 0 && !clipOccupied && inTick < outTick;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.addClipHere"_tr().c_str(),
                    nullptr,
                    false,
                    canAddClip
                )) {
                EditorAction action{EditorActionType::AddClip};
                action.id            = camera->id;
                action.tick          = inTick;
                action.secondaryTick = outTick;
                action.name          = "playback.refactorEditor.defaults.clip"_tr(camera->clips.size() + 1);
                action.speed         = 1.0f;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) seekTo(ctx, mLaneMenuTick);
            ImGui::Separator();
            bool const canReset = canResetCameraTrackClips(*camera, total);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.resetTrackClips"_tr().c_str(),
                    nullptr,
                    false,
                    canReset
                )) {
                EditorAction action{EditorActionType::ResetClipsToFullRange};
                action.id   = camera->id;
                action.name = "playback.refactorEditor.defaults.clip"_tr(1);
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-track-menu")) {
        {
            state::editing::model::CameraEntity const* camera = nullptr;
            if (project) {
                auto const found =
                    std::ranges::find(project->cameras, mTrackMenuCameraId, &state::editing::model::CameraEntity::id);
                if (found != project->cameras.end()) camera = &*found;
            }
            if (!camera) {
                ImGui::CloseCurrentPopup();
            } else {
                bool const editable = !camera->locked;
                if (mRenameCameraId != camera->id) {
                    mRenameCameraId = camera->id;
                    mRenameBuffer   = {};
                    camera->name.copy(mRenameBuffer.data(), mRenameBuffer.size() - 1);
                }
                ImGui::TextDisabled("%s", "playback.refactorEditor.timeline.renameTrack"_tr().c_str());
                ImGui::SetNextItemWidth(160.0f * metrics::scale());
                ImGui::BeginDisabled(!editable);
                bool const renameEntered = ImGui::InputText(
                    "##timeline-track-rename",
                    mRenameBuffer.data(),
                    mRenameBuffer.size(),
                    ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
                );
                bool const renameCommitted = renameEntered || ImGui::IsItemDeactivatedAfterEdit();
                ImGui::EndDisabled();
                if (editable && renameCommitted) {
                    std::string name  = mRenameBuffer.data();
                    auto const  first = name.find_first_not_of(" \t");
                    name              = first == std::string::npos ? std::string{}
                                                                   : name.substr(first, name.find_last_not_of(" \t") - first + 1);
                    if (!name.empty() && name != camera->name) {
                        EditorAction action{EditorActionType::RenameCamera};
                        action.id   = camera->id;
                        action.name = std::move(name);
                        ctx.submitAction(std::move(action));
                    }
                    mRenameCameraId.clear();
                    if (renameEntered) ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (ImGui::MenuItem((camera->enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                                     : "playback.refactorEditor.timeline.enableTrack"_tr())
                                        .c_str())) {
                    EditorAction action{EditorActionType::SetCameraEnabled};
                    action.id    = camera->id;
                    action.value = !camera->enabled;
                    ctx.submitAction(std::move(action));
                }
                if (ImGui::MenuItem((camera->locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                                    : "playback.refactorEditor.timeline.lockTrack"_tr())
                                        .c_str())) {
                    EditorAction action{EditorActionType::SetCameraLocked};
                    action.id    = camera->id;
                    action.value = !camera->locked;
                    ctx.submitAction(std::move(action));
                }
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.previewCamera"_tr().c_str(),
                        nullptr,
                        false,
                        state::editing::model::isCameraRenderable(*camera)
                    )) {
                    EditorAction action{EditorActionType::SetPreviewCamera};
                    action.id = camera->id;
                    ctx.submitAction(std::move(action));
                }
                ImGui::Separator();
                int const  cameraIndex = static_cast<int>(camera - project->cameras.data());
                int const  lastIndex   = static_cast<int>(project->cameras.size()) - 1;
                auto const moveTo      = [&](int target) {
                    EditorAction action{EditorActionType::MoveCamera};
                    action.id   = camera->id;
                    action.kind = target;
                    ctx.submitAction(std::move(action));
                };
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.moveTrackTop"_tr().c_str(),
                        nullptr,
                        false,
                        cameraIndex > 0
                    ))
                    moveTo(0);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.moveTrackUp"_tr().c_str(),
                        nullptr,
                        false,
                        cameraIndex > 0
                    ))
                    moveTo(cameraIndex - 1);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.moveTrackDown"_tr().c_str(),
                        nullptr,
                        false,
                        cameraIndex < lastIndex
                    ))
                    moveTo(cameraIndex + 1);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.moveTrackBottom"_tr().c_str(),
                        nullptr,
                        false,
                        cameraIndex < lastIndex
                    ))
                    moveTo(lastIndex);
                ImGui::Separator();
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.enableAllClips"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !camera->clips.empty()
                    )) {
                    EditorAction action{EditorActionType::SetAllClipsExportEnabled};
                    action.id    = camera->id;
                    action.value = true;
                    ctx.submitAction(std::move(action));
                }
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.disableAllClips"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !camera->clips.empty()
                    )) {
                    EditorAction action{EditorActionType::SetAllClipsExportEnabled};
                    action.id    = camera->id;
                    action.value = false;
                    ctx.submitAction(std::move(action));
                }
                bool const canResetTrackClips = canResetCameraTrackClips(*camera, ctx.state.totalTicks);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.resetTrackClips"_tr().c_str(),
                        nullptr,
                        false,
                        canResetTrackClips
                    )) {
                    EditorAction action{EditorActionType::ResetClipsToFullRange};
                    action.id   = camera->id;
                    action.name = "playback.refactorEditor.defaults.clip"_tr(1);
                    ctx.submitAction(std::move(action));
                    ctx.selection.clear();
                }
                ImGui::Separator();
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.clearKeyframes"_tr(camera->keysByTick.size()).c_str(),
                        nullptr,
                        false,
                        editable && !camera->keysByTick.empty()
                    )) {
                    EditorAction action{EditorActionType::ClearCameraKeyframes};
                    action.id = camera->id;
                    ctx.submitAction(std::move(action));
                    if (auto const* selected = ctx.selection.getAs<state::editing::model::SelectedKeyframe>();
                        selected && selected->trackId == camera->id) {
                        ctx.selection.select(state::editing::model::SelectedCamera{camera->id});
                    }
                }
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.deleteTrack"_tr().c_str(),
                        nullptr,
                        false,
                        editable && project->cameras.size() > 1
                    )) {
                    EditorAction action{EditorActionType::DeleteCamera};
                    action.id = camera->id;
                    ctx.submitAction(std::move(action));
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-scene-menu")) {
        auto const* scene = project ? state::editing::ClipOps::findScene(*project, mSceneMenuId) : nullptr;
        if (!scene) {
            ImGui::CloseCurrentPopup();
        } else {
            if (mSceneRenameId != scene->id) {
                mSceneRenameId     = scene->id;
                mSceneRenameBuffer = {};
                scene->name.copy(mSceneRenameBuffer.data(), mSceneRenameBuffer.size() - 1);
            }
            ImGui::TextDisabled("%s", "playback.refactorEditor.timeline.renameScene"_tr().c_str());
            if (mFocusSceneRename && ImGui::IsWindowAppearing()) {
                ImGui::SetKeyboardFocusHere();
                mFocusSceneRename = false;
            }
            ImGui::SetNextItemWidth(160.0f * metrics::scale());
            bool const renameEntered = ImGui::InputText(
                "##timeline-scene-rename",
                mSceneRenameBuffer.data(),
                mSceneRenameBuffer.size(),
                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
            );
            bool const renameCommitted = renameEntered || ImGui::IsItemDeactivatedAfterEdit();
            if (renameCommitted) {
                std::string name = trimWhitespace(mSceneRenameBuffer.data());
                if (!name.empty() && name != scene->name) {
                    EditorAction action{EditorActionType::RenameScene};
                    action.id   = scene->id;
                    action.name = std::move(name);
                    ctx.submitAction(std::move(action));
                }
                mSceneRenameId.clear();
                if (renameEntered) ImGui::CloseCurrentPopup();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.timeline.duplicateScene"_tr().c_str())) {
                EditorAction action{EditorActionType::DuplicateScene};
                action.id = scene->id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
            int const sceneIndex = static_cast<int>(scene - project->scenes.data());
            int const lastScene  = static_cast<int>(project->scenes.size()) - 1;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.moveSceneLeft"_tr().c_str(),
                    nullptr,
                    false,
                    sceneIndex > 0
                )) {
                EditorAction action{EditorActionType::MoveScene};
                action.id   = scene->id;
                action.kind = sceneIndex - 1;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.moveSceneRight"_tr().c_str(),
                    nullptr,
                    false,
                    sceneIndex < lastScene
                )) {
                EditorAction action{EditorActionType::MoveScene};
                action.id   = scene->id;
                action.kind = sceneIndex + 1;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            bool const canExport = ctx.state.capabilities.videoExport
                                && !exporting::isExportActive(ctx.state.exportStatus.state) && ctx.state.totalTicks > 0;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.exportScene"_tr().c_str(),
                    nullptr,
                    false,
                    canExport
                )) {
                ctx.dispatch(state::editor::actions::OpenExportScene{scene->id});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.deleteScene"_tr().c_str(),
                    nullptr,
                    false,
                    project->scenes.size() > 1
                )) {
                EditorAction action{EditorActionType::DeleteScene};
                action.id = scene->id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-clip-menu")) {
        auto const hit = project ? state::editing::ClipOps::findClipWithCamera(*project, mClipMenuClipId)
                                 : state::editing::ClipOps::ClipWithCamera{};
        if (!project || !hit) {
            ImGui::CloseCurrentPopup();
        } else {
            auto const* camera   = hit.camera;
            auto const* clip     = hit.clip;
            bool const  editable = !camera->locked && !clip->locked;
            if (mClipRenameId != clip->id) {
                mClipRenameId     = clip->id;
                mClipRenameBuffer = {};
                clip->name.copy(mClipRenameBuffer.data(), mClipRenameBuffer.size() - 1);
            }
            ImGui::TextDisabled("%s", "playback.refactorEditor.timeline.renameClip"_tr().c_str());
            if (mFocusClipRename && ImGui::IsWindowAppearing()) {
                ImGui::SetKeyboardFocusHere();
                mFocusClipRename = false;
            }
            ImGui::SetNextItemWidth(160.0f * metrics::scale());
            ImGui::BeginDisabled(!editable);
            bool const renameEntered = ImGui::InputText(
                "##timeline-clip-rename",
                mClipRenameBuffer.data(),
                mClipRenameBuffer.size(),
                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
            );
            bool const renameCommitted = renameEntered || ImGui::IsItemDeactivatedAfterEdit();
            ImGui::EndDisabled();
            if (editable && renameCommitted) {
                std::string name = trimWhitespace(mClipRenameBuffer.data());
                if (!name.empty() && name != clip->name) {
                    EditorAction action{EditorActionType::RenameClip};
                    action.id   = clip->id;
                    action.name = std::move(name);
                    ctx.submitAction(std::move(action));
                }
                mClipRenameId.clear();
                if (renameEntered) ImGui::CloseCurrentPopup();
            }
            ImGui::Separator();
            drawAddAndPasteKeyframeItems(*camera, mClipMenuTick);
            ImGui::Separator();
            int const playheadTick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.splitClipHere"_tr().c_str(),
                    nullptr,
                    false,
                    editable && clip->inTick < mClipMenuTick && mClipMenuTick < clip->outTick
                )) {
                EditorAction action{EditorActionType::SplitClip};
                action.id   = clip->id;
                action.tick = mClipMenuTick;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.splitClip"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::SplitClip).c_str(),
                    false,
                    editable && clip->inTick < playheadTick && playheadTick < clip->outTick
                )) {
                EditorAction action{EditorActionType::SplitClip};
                action.id   = clip->id;
                action.tick = playheadTick;
                ctx.submitAction(std::move(action));
            }
            auto const [minIn, maxOut] = clipBoundsOnCamera(*camera, *clip, ctx.state.totalTicks);
            bool const canTrimIn =
                editable && playheadTick >= minIn && playheadTick < clip->outTick && playheadTick != clip->inTick;
            bool const canTrimOut =
                editable && playheadTick > clip->inTick && playheadTick <= maxOut && playheadTick != clip->outTick;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.trimClipInToPlayhead"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::TrimClipInToPlayhead).c_str(),
                    false,
                    canTrimIn
                )) {
                EditorAction action{EditorActionType::MoveAndTrimClip};
                action.id            = clip->id;
                action.tick          = playheadTick;
                action.secondaryTick = clip->outTick;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.trimClipOutToPlayhead"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::TrimClipOutToPlayhead).c_str(),
                    false,
                    canTrimOut
                )) {
                EditorAction action{EditorActionType::MoveAndTrimClip};
                action.id            = clip->id;
                action.tick          = clip->inTick;
                action.secondaryTick = playheadTick;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.toggleClipExport"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::ToggleClipExport).c_str(),
                    clip->exportEnabled,
                    !camera->locked
                )) {
                EditorAction action{EditorActionType::SetClipExportEnabled};
                action.id    = clip->id;
                action.value = !clip->exportEnabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    (clip->locked ? "playback.refactorEditor.timeline.unlockClip"_tr()
                                  : "playback.refactorEditor.timeline.lockClip"_tr())
                        .c_str(),
                    nullptr,
                    clip->locked,
                    !camera->locked
                )) {
                EditorAction action{EditorActionType::SetClipLocked};
                action.id    = clip->id;
                action.value = !clip->locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            bool const canExport = ctx.state.capabilities.videoExport
                                && !exporting::isExportActive(ctx.state.exportStatus.state) && ctx.state.totalTicks > 0;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.exportClip"_tr().c_str(),
                    nullptr,
                    false,
                    canExport
                )) {
                ctx.dispatch(state::editor::actions::OpenExportSingleClip{clip->id});
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.deleteClip"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                EditorAction action{EditorActionType::DeleteClip};
                action.id = clip->id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-ruler-menu")) {
        int const total = ctx.state.totalTicks;
        if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) seekTo(ctx, mRulerMenuTick);
        bool const markerFree = project && std::ranges::none_of(project->markers, [&](auto const& marker) {
                                    return marker.tick == mRulerMenuTick;
                                });
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.addMarkerHere"_tr().c_str(),
                nullptr,
                false,
                markerFree
            )) {
            addMarkerAt(ctx, mRulerMenuTick);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("playback.refactorEditor.timeline.setInPoint"_tr().c_str(), nullptr, false, total > 0)) {
            int const tick = std::clamp(mRulerMenuTick, 0, std::max(0, total - 1));
            int       out  = ctx.ui.exportUi.endTick.value_or(-1);
            if (out <= tick) out = total;
            if (tick <= 0 && out >= total) {
                ctx.dispatch(state::editor::actions::ClearExportRange{});
            } else {
                ctx.dispatch(state::editor::actions::SetExportRange{tick, out});
            }
        }
        if (ImGui::MenuItem("playback.refactorEditor.timeline.setOutPoint"_tr().c_str(), nullptr, false, total > 0)) {
            int const tick = std::clamp(mRulerMenuTick, std::min(1, total), total);
            int       in   = ctx.ui.exportUi.startTick.value_or(-1);
            if (in < 0 || in >= tick) in = 0;
            if (in <= 0 && tick >= total) {
                ctx.dispatch(state::editor::actions::ClearExportRange{});
            } else {
                ctx.dispatch(state::editor::actions::SetExportRange{in, tick});
            }
        }
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.jumpToInPoint"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::JumpExportIn).c_str(),
                false,
                total > 0
            )) {
            seekTo(
                ctx,
                state::editing::TimelineNavigation::resolveExportPointTick(
                    total,
                    ctx.ui.exportUi.startTick.value_or(-1),
                    ctx.ui.exportUi.endTick.value_or(-1),
                    false
                )
            );
        }
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.jumpToOutPoint"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::JumpExportOut).c_str(),
                false,
                total > 0
            )) {
            seekTo(
                ctx,
                state::editing::TimelineNavigation::resolveExportPointTick(
                    total,
                    ctx.ui.exportUi.startTick.value_or(-1),
                    ctx.ui.exportUi.endTick.value_or(-1),
                    true
                )
            );
        }
        bool const ranged = ctx.ui.exportUi.startTick.value_or(-1) > 0
                         || (ctx.ui.exportUi.endTick.value_or(-1) >= 0 && ctx.ui.exportUi.endTick.value_or(-1) < total);
        if (ImGui::MenuItem(
                "playback.refactorEditor.timeline.clearExportRange"_tr().c_str(),
                input::KeyMap::displayString(input::EditorKeybind::ClearExportRange).c_str(),
                false,
                ranged
            )) {
            ctx.dispatch(state::editor::actions::ClearExportRange{});
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-marker-menu")) {
        state::editing::model::Marker const* marker = nullptr;
        if (project) {
            auto const found = std::ranges::find(project->markers, mMarkerMenuId, &state::editing::model::Marker::id);
            if (found != project->markers.end()) marker = &*found;
        }
        if (!marker) {
            ImGui::CloseCurrentPopup();
        } else {
            if (mMarkerRenameId != marker->id) {
                mMarkerRenameId     = marker->id;
                mMarkerRenameBuffer = {};
                marker->label.copy(mMarkerRenameBuffer.data(), mMarkerRenameBuffer.size() - 1);
            }
            ImGui::TextDisabled("%s", "playback.refactorEditor.timeline.renameMarker"_tr().c_str());
            ImGui::SetNextItemWidth(160.0f * metrics::scale());
            bool const entered = ImGui::InputText(
                "##timeline-marker-rename",
                mMarkerRenameBuffer.data(),
                mMarkerRenameBuffer.size(),
                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
            );
            if (entered || ImGui::IsItemDeactivatedAfterEdit()) {
                std::string label = mMarkerRenameBuffer.data();
                if (!label.empty() && label != marker->label) {
                    EditorAction action{EditorActionType::RenameMarker};
                    action.id   = marker->id;
                    action.name = std::move(label);
                    ctx.submitAction(std::move(action));
                }
                mMarkerRenameId.clear();
                if (entered) ImGui::CloseCurrentPopup();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekToMarker"_tr().c_str()))
                seekTo(ctx, marker->tick);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeline.deleteMarker"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str()
                )) {
                EditorAction action{EditorActionType::DeleteMarker};
                action.id = marker->id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-speed-keyframe-menu")) {
        auto const keyIt = project ? project->speedTrack.keysByTick.find(mSpeedKeyframeMenuTick)
                                   : std::map<int, state::editing::model::SpeedKeyframe>::const_iterator{};
        if (!project || keyIt == project->speedTrack.keysByTick.end()) {
            ImGui::CloseCurrentPopup();
        } else {
            bool const editable              = !project->speedTrack.locked;
            auto const setSpeedInterpolation = [&](char const* label, CameraInterpolationType type) {
                if (ImGui::MenuItem(label, nullptr, keyIt->second.interpolationType == type, editable)) {
                    EditorAction action{EditorActionType::SetSpeedKeyframeInterpolation};
                    action.tick = mSpeedKeyframeMenuTick;
                    action.kind = static_cast<int>(type);
                    ctx.submitAction(std::move(action));
                }
            };
            if (ImGui::BeginMenu("playback.refactorEditor.details.interpolation"_tr().c_str(), editable)) {
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.smooth"_tr().c_str(),
                    CameraInterpolationType::Smooth
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.linear"_tr().c_str(),
                    CameraInterpolationType::Linear
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.hold"_tr().c_str(),
                    CameraInterpolationType::Hold
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeIn"_tr().c_str(),
                    CameraInterpolationType::EaseIn
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeOut"_tr().c_str(),
                    CameraInterpolationType::EaseOut
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeInOut"_tr().c_str(),
                    CameraInterpolationType::EaseInOut
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.hermite"_tr().c_str(),
                    CameraInterpolationType::Hermite
                );
                setSpeedInterpolation(
                    "playback.refactorEditor.details.interpolationType.cubicBezier"_tr().c_str(),
                    CameraInterpolationType::CubicBezier
                );
                ImGui::EndMenu();
            }
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) {
                seekTo(ctx, mSpeedKeyframeMenuTick);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.speed.deleteKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                EditorAction action{EditorActionType::DeleteSpeedKeyframe};
                action.tick = mSpeedKeyframeMenuTick;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-add-track-menu")) {
        std::string const cameraItem =
            std::string(ICON_CAMERA) + "  " + "playback.refactorEditor.timeline.addCameraTrack"_tr();
        if (ImGui::MenuItem(cameraItem.c_str())) {
            ctx.submitAction({EditorActionType::AddFreeCamera});
        }
        bool const        hasSpeedTrack = project && project->speedTrack.isVisible();
        std::string const speedItem =
            std::string(ICON_CHEVRONS_RIGHT) + "  " + "playback.refactorEditor.timeline.addSpeedTrack"_tr();
        if (ImGui::MenuItem(speedItem.c_str(), nullptr, hasSpeedTrack, !hasSpeedTrack)) {
            ctx.submitAction({EditorActionType::AddSpeedTrack});
            queueSpeedTrackSelection();
        }
        bool const        hasFreezeTrack = project && project->freezeTrack.isVisible();
        std::string const freezeItem =
            std::string(ICON_FREEZE) + "  " + "playback.refactorEditor.timeline.addFreezeTrack"_tr();
        if (ImGui::MenuItem(freezeItem.c_str(), nullptr, hasFreezeTrack, !hasFreezeTrack)) {
            ctx.submitAction({EditorActionType::AddFreezeTrack});
            queueFreezeTrackSelection();
        }
        bool const        hasTimelapseTrack = project && project->timelapseTrack.isVisible();
        std::string const timelapseItem =
            std::string(ICON_TIMELAPSE) + "  " + "playback.refactorEditor.timeline.addTimelapseTrack"_tr();
        if (ImGui::MenuItem(timelapseItem.c_str(), nullptr, hasTimelapseTrack, !hasTimelapseTrack)) {
            ctx.submitAction({EditorActionType::AddTimelapseTrack});
            queueTimelapseTrackSelection();
        }
        bool const        hasTimeOfDayTrack = project && project->timeOfDayTrack.isVisible();
        std::string const timeOfDayItem =
            std::string(ICON_CLOCK) + "  " + "playback.refactorEditor.timeOfDay.addTrack"_tr();
        if (ImGui::MenuItem(timeOfDayItem.c_str(), nullptr, hasTimeOfDayTrack, !hasTimeOfDayTrack)) {
            ctx.submitAction({EditorActionType::AddTimeOfDayTrack});
            queueTimeOfDayTrackSelection();
        }
        bool const        hasWeatherTrack = project && project->weatherTrack.isVisible();
        std::string const weatherItem =
            std::string(ICON_WEATHER) + "  " + "playback.refactorEditor.weather.addTrack"_tr();
        if (ImGui::MenuItem(weatherItem.c_str(), nullptr, hasWeatherTrack, !hasWeatherTrack)) {
            ctx.submitAction({EditorActionType::AddWeatherTrack});
            queueWeatherTrackSelection();
        }
        std::string const audioItem =
            std::string(ICON_AUDIO) + "  " + "playback.refactorEditor.timeline.addAudioTrack"_tr();
        if (ImGui::MenuItem(audioItem.c_str())) {
            std::string const newTrackId =
                project ? state::editing::ClipOps::nextAudioTrackId(*project) : std::string{};
            ctx.submitAction({EditorActionType::AddAudioTrack});
            if (!newTrackId.empty()) queueAudioTrackSelection(newTrackId);
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-speed-menu")) {
        if (!project || !project->speedTrack.isVisible()) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  playheadTick     = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            bool const editable         = !project->speedTrack.locked;
            bool const hasKeyAtPlayhead = project->speedTrack.keysByTick.contains(playheadTick);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.speed.addKeyframeAtPlayhead"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !hasKeyAtPlayhead
                )) {
                float const sampled = static_cast<float>(
                    keyframe::sampleSpeedTrackAt(project->speedTrack, static_cast<long double>(playheadTick))
                );
                EditorAction action{EditorActionType::AddSpeedKeyframe};
                action.tick       = playheadTick;
                action.speedValue = sampled;
                ctx.submitAction(std::move(action));
                queueSpeedKeyframeSelection(playheadTick);
                ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
            }
            if (mSpeedLaneMenuTick >= 0 && mSpeedLaneMenuTick != playheadTick) {
                bool const hasKeyAtMenu = project->speedTrack.keysByTick.contains(mSpeedLaneMenuTick);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.speed.addKeyframe"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !hasKeyAtMenu
                    )) {
                    float const sampled = static_cast<float>(
                        keyframe::sampleSpeedTrackAt(project->speedTrack, static_cast<long double>(mSpeedLaneMenuTick))
                    );
                    EditorAction action{EditorActionType::AddSpeedKeyframe};
                    action.tick       = mSpeedLaneMenuTick;
                    action.speedValue = sampled;
                    ctx.submitAction(std::move(action));
                    queueSpeedKeyframeSelection(mSpeedLaneMenuTick);
                    ctx.dispatch(state::editor::actions::ShowSelectionInspector{});
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem((project->speedTrack.enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                                             : "playback.refactorEditor.timeline.enableTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetSpeedTrackEnabled};
                action.value = !project->speedTrack.enabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem((project->speedTrack.locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                                            : "playback.refactorEditor.timeline.lockTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetSpeedTrackLocked};
                action.value = !project->speedTrack.locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.speed.clearKeyframes"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !project->speedTrack.keysByTick.empty()
                )) {
                EditorAction action{EditorActionType::ClearSpeedKeyframes};
                ctx.submitAction(std::move(action));
                if (ctx.selection.selectedSpeedKeyframe().has_value()) {
                    ctx.selection.selectSpeedTrack();
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.speed.removeTrack"_tr().c_str(), nullptr, false, editable)) {
                ctx.submitAction({EditorActionType::RemoveSpeedTrack});
                if (ctx.selection.isSpeedTrackSelected() || ctx.selection.selectedSpeedKeyframe().has_value()) {
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-freeze-keyframe-menu")) {
        auto const keyIt = project ? project->freezeTrack.keysByTick.find(mFreezeKeyframeMenuTick)
                                   : std::map<int, state::editing::model::FreezeKeyframe>::const_iterator{};
        if (!project || keyIt == project->freezeTrack.keysByTick.end()) {
            ImGui::CloseCurrentPopup();
        } else {
            bool const editable = !project->freezeTrack.locked;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.freeze.frozen"_tr().c_str(),
                    nullptr,
                    keyIt->second.frozen,
                    editable
                )) {
                EditorAction action{EditorActionType::SetFreezeKeyframe};
                action.tick  = mFreezeKeyframeMenuTick;
                action.value = !keyIt->second.frozen;
                action.kind  = keyIt->second.frozenDelay;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) {
                seekTo(ctx, mFreezeKeyframeMenuTick);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.freeze.deleteKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                EditorAction action{EditorActionType::DeleteFreezeKeyframe};
                action.tick = mFreezeKeyframeMenuTick;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-freeze-menu")) {
        if (!project || !project->freezeTrack.isVisible()) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  playheadTick     = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            bool const editable         = !project->freezeTrack.locked;
            bool const hasKeyAtPlayhead = project->freezeTrack.keysByTick.contains(playheadTick);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.freeze.addKeyframeAtPlayhead"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !hasKeyAtPlayhead
                )) {
                addFreezeKeyframeAt(ctx, playheadTick);
            }
            if (mFreezeLaneMenuTick >= 0 && mFreezeLaneMenuTick != playheadTick) {
                bool const hasKeyAtMenu = project->freezeTrack.keysByTick.contains(mFreezeLaneMenuTick);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.freeze.addKeyframe"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !hasKeyAtMenu
                    )) {
                    addFreezeKeyframeAt(ctx, mFreezeLaneMenuTick);
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem((project->freezeTrack.enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                                              : "playback.refactorEditor.timeline.enableTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetFreezeTrackEnabled};
                action.value = !project->freezeTrack.enabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem((project->freezeTrack.locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                                             : "playback.refactorEditor.timeline.lockTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetFreezeTrackLocked};
                action.value = !project->freezeTrack.locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.freeze.clearKeyframes"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !project->freezeTrack.keysByTick.empty()
                )) {
                ctx.submitAction({EditorActionType::ClearFreezeKeyframes});
                if (ctx.selection.selectedFreezeKeyframe().has_value()) {
                    ctx.selection.selectFreezeTrack();
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.freeze.removeTrack"_tr().c_str(), nullptr, false, editable)) {
                ctx.submitAction({EditorActionType::RemoveFreezeTrack});
                if (ctx.selection.isFreezeTrackSelected() || ctx.selection.selectedFreezeKeyframe().has_value()) {
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-timelapse-keyframe-menu")) {
        auto const keyIt = project ? project->timelapseTrack.keysByTick.find(mTimelapseKeyframeMenuTick)
                                   : std::map<int, state::editing::model::TimelapseKeyframe>::const_iterator{};
        if (!project || keyIt == project->timelapseTrack.keysByTick.end()) {
            ImGui::CloseCurrentPopup();
        } else {
            bool const editable = !project->timelapseTrack.locked;
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) {
                seekTo(ctx, mTimelapseKeyframeMenuTick);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timelapse.deleteKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                EditorAction action{EditorActionType::DeleteTimelapseKeyframe};
                action.tick = mTimelapseKeyframeMenuTick;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-timelapse-menu")) {
        if (!project || !project->timelapseTrack.isVisible()) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  playheadTick     = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            bool const editable         = !project->timelapseTrack.locked;
            bool const hasKeyAtPlayhead = project->timelapseTrack.keysByTick.contains(playheadTick);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timelapse.addKeyframeAtPlayhead"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !hasKeyAtPlayhead
                )) {
                addTimelapseKeyframeAt(ctx, playheadTick);
            }
            if (mTimelapseLaneMenuTick >= 0 && mTimelapseLaneMenuTick != playheadTick) {
                bool const hasKeyAtMenu = project->timelapseTrack.keysByTick.contains(mTimelapseLaneMenuTick);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timelapse.addKeyframe"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !hasKeyAtMenu
                    )) {
                    addTimelapseKeyframeAt(ctx, mTimelapseLaneMenuTick);
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem((project->timelapseTrack.enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                                                 : "playback.refactorEditor.timeline.enableTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetTimelapseTrackEnabled};
                action.value = !project->timelapseTrack.enabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem((project->timelapseTrack.locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                                                : "playback.refactorEditor.timeline.lockTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetTimelapseTrackLocked};
                action.value = !project->timelapseTrack.locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timelapse.clearKeyframes"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !project->timelapseTrack.keysByTick.empty()
                )) {
                ctx.submitAction({EditorActionType::ClearTimelapseKeyframes});
                if (ctx.selection.selectedTimelapseKeyframe().has_value()) {
                    ctx.selection.selectTimelapseTrack();
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timelapse.removeTrack"_tr().c_str(),
                    nullptr,
                    false,
                    editable
                )) {
                ctx.submitAction({EditorActionType::RemoveTimelapseTrack});
                if (ctx.selection.isTimelapseTrackSelected() || ctx.selection.selectedTimelapseKeyframe().has_value()) {
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-time-of-day-keyframe-menu")) {
        auto const keyIt = project ? project->timeOfDayTrack.keysByTick.find(mTimeOfDayKeyframeMenuTick)
                                   : std::map<int, state::editing::model::TimeOfDayKeyframe>::const_iterator{};
        if (!project || keyIt == project->timeOfDayTrack.keysByTick.end()) {
            ImGui::CloseCurrentPopup();
        } else {
            bool const                             editable      = !project->timeOfDayTrack.locked;
            std::vector<int> const                 selectedTicks = ctx.selection.selectedTimeOfDayKeyframes();
            bool const                             group = mTimeOfDayKeyframeMenuGroup && selectedTicks.size() > 1;
            std::optional<CameraInterpolationType> sharedInterp;
            bool                                   mixedInterp = false;
            if (group) {
                for (int const tick : selectedTicks) {
                    auto const it = project->timeOfDayTrack.keysByTick.find(tick);
                    if (it == project->timeOfDayTrack.keysByTick.end()) continue;
                    if (!sharedInterp) sharedInterp = it->second.interpolationType;
                    else if (*sharedInterp != it->second.interpolationType) mixedInterp = true;
                }
            } else {
                sharedInterp = keyIt->second.interpolationType;
            }
            auto const setTimeOfDayInterpolation = [&](char const* label, CameraInterpolationType type) {
                bool const checked = !mixedInterp && sharedInterp && *sharedInterp == type;
                if (ImGui::MenuItem(label, nullptr, checked, editable)) {
                    if (group) {
                        EditorAction action{EditorActionType::SetTimeOfDayKeyframesInterpolation};
                        action.ticks = selectedTicks;
                        action.kind  = static_cast<int>(type);
                        ctx.submitAction(std::move(action));
                    } else {
                        EditorAction action{EditorActionType::SetTimeOfDayKeyframeInterpolation};
                        action.tick = mTimeOfDayKeyframeMenuTick;
                        action.kind = static_cast<int>(type);
                        ctx.submitAction(std::move(action));
                    }
                }
            };
            if (ImGui::BeginMenu("playback.refactorEditor.details.interpolation"_tr().c_str(), editable)) {
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.smooth"_tr().c_str(),
                    CameraInterpolationType::Smooth
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.linear"_tr().c_str(),
                    CameraInterpolationType::Linear
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.hold"_tr().c_str(),
                    CameraInterpolationType::Hold
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeIn"_tr().c_str(),
                    CameraInterpolationType::EaseIn
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeOut"_tr().c_str(),
                    CameraInterpolationType::EaseOut
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.easeInOut"_tr().c_str(),
                    CameraInterpolationType::EaseInOut
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.hermite"_tr().c_str(),
                    CameraInterpolationType::Hermite
                );
                setTimeOfDayInterpolation(
                    "playback.refactorEditor.details.interpolationType.cubicBezier"_tr().c_str(),
                    CameraInterpolationType::CubicBezier
                );
                ImGui::EndMenu();
            }
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) {
                seekTo(ctx, mTimeOfDayKeyframeMenuTick);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    group ? "playback.refactorEditor.details.deleteKeyframes"_tr(selectedTicks.size()).c_str()
                          : "playback.refactorEditor.details.deleteKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                if (group) {
                    deleteSelection(ctx);
                } else {
                    EditorAction action{EditorActionType::RemoveTimeOfDayKeyframe};
                    action.tick = mTimeOfDayKeyframeMenuTick;
                    ctx.submitAction(std::move(action));
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-time-of-day-menu")) {
        if (!project || !project->timeOfDayTrack.isVisible()) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  playheadTick     = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            bool const editable         = !project->timeOfDayTrack.locked;
            bool const hasKeyAtPlayhead = project->timeOfDayTrack.keysByTick.contains(playheadTick);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeOfDay.addKeyframe"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !hasKeyAtPlayhead
                )) {
                addTimeOfDayKeyframeAt(ctx, playheadTick);
            }
            if (mTimeOfDayLaneMenuTick >= 0 && mTimeOfDayLaneMenuTick != playheadTick) {
                bool const hasKeyAtMenu = project->timeOfDayTrack.keysByTick.contains(mTimeOfDayLaneMenuTick);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.addKeyframeHere"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !hasKeyAtMenu
                    )) {
                    addTimeOfDayKeyframeAt(ctx, mTimeOfDayLaneMenuTick);
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem((project->timeOfDayTrack.enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                                                 : "playback.refactorEditor.timeline.enableTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetTimeOfDayTrackEnabled};
                action.value = !project->timeOfDayTrack.enabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem((project->timeOfDayTrack.locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                                                : "playback.refactorEditor.timeline.lockTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetTimeOfDayTrackLocked};
                action.value = !project->timeOfDayTrack.locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeOfDay.clearKeyframes"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !project->timeOfDayTrack.keysByTick.empty()
                )) {
                ctx.submitAction({EditorActionType::ClearTimeOfDayKeyframes});
                if (!ctx.selection.selectedTimeOfDayKeyframes().empty()) {
                    ctx.selection.selectTimeOfDayTrack();
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.timeOfDay.removeTrack"_tr().c_str(),
                    nullptr,
                    false,
                    editable
                )) {
                ctx.submitAction({EditorActionType::RemoveTimeOfDayTrack});
                if (ctx.selection.isTimeOfDayTrackSelected() || !ctx.selection.selectedTimeOfDayKeyframes().empty()) {
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##weather-keyframe-menu")) {
        auto const keyIt = project ? project->weatherTrack.keysByTick.find(mWeatherKeyframeMenuTick)
                                   : std::map<int, state::editing::model::WeatherKeyframe>::const_iterator{};
        if (!project || keyIt == project->weatherTrack.keysByTick.end()) {
            ImGui::CloseCurrentPopup();
        } else {
            bool const             editable      = !project->weatherTrack.locked;
            std::vector<int> const selectedTicks = ctx.selection.selectedWeatherKeyframes();
            bool const             group         = mWeatherKeyframeMenuGroup && selectedTicks.size() > 1;
            using Weather                        = state::editing::model::WeatherOverride;
            std::optional<Weather> sharedMode;
            bool                   mixedMode = false;
            if (group) {
                for (int const tick : selectedTicks) {
                    auto const it = project->weatherTrack.keysByTick.find(tick);
                    if (it == project->weatherTrack.keysByTick.end()) continue;
                    if (!sharedMode) sharedMode = it->second.weather;
                    else if (*sharedMode != it->second.weather) mixedMode = true;
                }
            } else {
                sharedMode = keyIt->second.weather;
            }
            constexpr std::array<Weather, 6> kWeatherModes{
                Weather::Recorded,
                Weather::Clear,
                Weather::Overcast,
                Weather::Rain,
                Weather::Snow,
                Weather::Thunder,
            };
            for (Weather const mode : kWeatherModes) {
                bool const        checked = !mixedMode && sharedMode && *sharedMode == mode;
                std::string const label   = std::string(weatherModeIcon(mode)) + "  " + weatherModeLabel(mode);
                if (ImGui::MenuItem(label.c_str(), nullptr, checked, editable)) {
                    if (group) {
                        EditorAction action{EditorActionType::SetWeatherKeyframesValue};
                        action.ticks = selectedTicks;
                        action.kind  = static_cast<int>(mode);
                        ctx.submitAction(std::move(action));
                    } else {
                        EditorAction action{EditorActionType::SetWeatherKeyframeValue};
                        action.tick = mWeatherKeyframeMenuTick;
                        action.kind = static_cast<int>(mode);
                        ctx.submitAction(std::move(action));
                    }
                }
            }
            ImGui::Separator();
            if (!group && ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) {
                seekTo(ctx, mWeatherKeyframeMenuTick);
            }
            if (ImGui::MenuItem(
                    group ? "playback.refactorEditor.details.deleteKeyframes"_tr(selectedTicks.size()).c_str()
                          : "playback.refactorEditor.details.deleteKeyframe"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                if (group) {
                    deleteSelection(ctx);
                } else {
                    EditorAction action{EditorActionType::RemoveWeatherKeyframe};
                    action.tick = mWeatherKeyframeMenuTick;
                    ctx.submitAction(std::move(action));
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##weather-lane-menu")) {
        if (!project || !project->weatherTrack.isVisible()) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  playheadTick     = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            bool const editable         = !project->weatherTrack.locked;
            bool const hasKeyAtPlayhead = project->weatherTrack.keysByTick.contains(playheadTick);
            if (ImGui::MenuItem(
                    "playback.refactorEditor.weather.addKeyframeAtPlayhead"_tr().c_str(),
                    nullptr,
                    false,
                    editable && !hasKeyAtPlayhead
                )) {
                addWeatherKeyframeAt(ctx, playheadTick);
            }
            if (mWeatherLaneMenuTick >= 0 && mWeatherLaneMenuTick != playheadTick) {
                bool const hasKeyAtMenu = project->weatherTrack.keysByTick.contains(mWeatherLaneMenuTick);
                if (ImGui::MenuItem(
                        "playback.refactorEditor.timeline.addKeyframeHere"_tr().c_str(),
                        nullptr,
                        false,
                        editable && !hasKeyAtMenu
                    )) {
                    addWeatherKeyframeAt(ctx, mWeatherLaneMenuTick);
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem((project->weatherTrack.enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                                               : "playback.refactorEditor.timeline.enableTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetWeatherTrackEnabled};
                action.value = !project->weatherTrack.enabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem((project->weatherTrack.locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                                              : "playback.refactorEditor.timeline.lockTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetWeatherTrackLocked};
                action.value = !project->weatherTrack.locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.weather.removeTrack"_tr().c_str(), nullptr, false, editable)) {
                ctx.submitAction({EditorActionType::RemoveWeatherTrack});
                if (ctx.selection.isWeatherTrackSelected() || !ctx.selection.selectedWeatherKeyframes().empty()) {
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-audio-clip-menu")) {
        auto const* track =
            project ? state::editing::ClipOps::findAudioTrack(*project, mAudioClipMenuTrackId) : nullptr;
        auto const* clip = track ? state::editing::ClipOps::findAudioClip(*track, mAudioClipMenuClipId) : nullptr;
        if (!project || !track || !clip) {
            ImGui::CloseCurrentPopup();
        } else {
            bool const editable = !track->locked;
            if (ImGui::MenuItem(
                    (clip->muted ? "playback.refactorEditor.audio.unmuteClip"_tr()
                                 : "playback.refactorEditor.audio.muteClip"_tr())
                        .c_str(),
                    nullptr,
                    clip->muted,
                    editable
                )) {
                EditorAction action{EditorActionType::SetAudioClipProps};
                action.id               = track->id;
                action.secondaryId      = clip->id;
                action.trimStartSeconds = clip->trimStartSeconds;
                action.durationSeconds  = clip->durationSeconds;
                action.volume           = clip->volume;
                action.muted            = !clip->muted;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem("playback.refactorEditor.timeline.seekHere"_tr().c_str())) {
                seekTo(ctx, clip->startTick);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    "playback.refactorEditor.audio.deleteClip"_tr().c_str(),
                    input::KeyMap::displayString(input::EditorKeybind::DeleteSelection).c_str(),
                    false,
                    editable
                )) {
                EditorAction action{EditorActionType::RemoveAudioClip};
                action.id          = track->id;
                action.secondaryId = clip->id;
                ctx.submitAction(std::move(action));
                ctx.selection.clear();
            }
        }
        widgets::endAnchoredPopup();
    }

    if (widgets::beginAnchoredPopup("##timeline-audio-menu")) {
        auto const* track = project ? state::editing::ClipOps::findAudioTrack(*project, mAudioTrackMenuId) : nullptr;
        if (!project || !track) {
            ImGui::CloseCurrentPopup();
        } else {
            int const  playheadTick = mPendingSeekTick >= 0 ? mPendingSeekTick : ctx.state.currentTick;
            bool const editable     = !track->locked;
            if (ImGui::MenuItem(
                    "playback.refactorEditor.audio.addAudioAtPlayhead"_tr().c_str(),
                    nullptr,
                    false,
                    editable
                )) {
                promptAndAddAudioClip(ctx, track->id, playheadTick);
            }
            if (mAudioLaneMenuTick >= 0 && mAudioLaneMenuTick != playheadTick) {
                if (ImGui::MenuItem(
                        "playback.refactorEditor.audio.addAudioAtCursor"_tr().c_str(),
                        nullptr,
                        false,
                        editable
                    )) {
                    promptAndAddAudioClip(ctx, track->id, mAudioLaneMenuTick);
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem(
                    (track->muted ? "playback.refactorEditor.audio.unmuteTrack"_tr()
                                  : "playback.refactorEditor.audio.muteTrack"_tr())
                        .c_str(),
                    nullptr,
                    track->muted,
                    editable
                )) {
                EditorAction action{EditorActionType::SetAudioTrackMuted};
                action.id    = track->id;
                action.value = !track->muted;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem(
                    (track->enabled ? "playback.refactorEditor.timeline.disableTrack"_tr()
                                    : "playback.refactorEditor.timeline.enableTrack"_tr())
                        .c_str(),
                    nullptr,
                    false,
                    editable
                )) {
                EditorAction action{EditorActionType::SetAudioTrackEnabled};
                action.id    = track->id;
                action.value = !track->enabled;
                ctx.submitAction(std::move(action));
            }
            if (ImGui::MenuItem((track->locked ? "playback.refactorEditor.timeline.unlockTrack"_tr()
                                               : "playback.refactorEditor.timeline.lockTrack"_tr())
                                    .c_str())) {
                EditorAction action{EditorActionType::SetAudioTrackLocked};
                action.id    = track->id;
                action.value = !track->locked;
                ctx.submitAction(std::move(action));
            }
            ImGui::Separator();
            if (ImGui::MenuItem("playback.refactorEditor.audio.removeTrack"_tr().c_str(), nullptr, false, editable)) {
                EditorAction action{EditorActionType::RemoveAudioTrack};
                action.id = track->id;
                ctx.submitAction(std::move(action));
                if (ctx.selection.selectedAudioTrackId() == track->id
                    || (ctx.selection.selectedAudioClip() && ctx.selection.selectedAudioClip()->trackId == track->id)) {
                    ctx.selection.clear();
                }
            }
        }
        widgets::endAnchoredPopup();
    }
}

} // namespace playback::editor::ui

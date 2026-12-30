#include "ViewportPanel.h"

#include "EntityMenuModel.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ui/HostUi.h"
#include "playback/state/editing/TimelineNavigation.h"

#include "imgui.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"

#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace playback::editor::ui {
using namespace playback::state;

using namespace playback::i18n::literals;

namespace {

// Pixels around an entity's projected box that still count as clicking it.
constexpr float kPickSlackPixels = 6.0f;
// Farthest block the empty-space menu reports under the cursor.
constexpr float kPickBlockDistance = 256.0f;

void submitFollow(EditorFrameContext const& ctx, std::string choice) {
    EditorAction action{EditorActionType::SetFollowRecordedPlayer};
    action.value = true;
    action.id    = std::move(choice);
    ctx.submitAction(std::move(action));
}

std::string entityMenuLabel(state::ViewportEntityView const& entity) {
    if (entity.recorder) return "playback.refactorEditor.playerPicker.recorder"_tr() + " (" + entity.label + ")";
    return entity.label;
}

struct SubjectSelectionInfo {
    std::vector<editing::model::KeyframeRef> refs;
    bool                                     anyUnlocked{};
    bool                                     allSameSubject{true};
};

SubjectSelectionInfo collectSelectedPersonKeyframes(EditorFrameContext const& ctx, std::string_view choice) {
    SubjectSelectionInfo info;
    auto const           project = ctx.state.project;
    if (!project) return info;
    for (auto const& entry : ctx.selection.keyframes()) {
        auto const it =
            std::ranges::find_if(project->cameras, [&](auto const& camera) { return camera.id == entry.trackId; });
        if (it == project->cameras.end()) continue;
        auto const key = it->keysByTick.find(entry.tick);
        if (key == it->keysByTick.end()) continue;
        if (key->second.mode == editing::model::CameraKeyframeMode::Interpolated) continue;
        info.refs.push_back({entry.trackId, entry.tick, std::nullopt});
        info.anyUnlocked    |= !it->locked;
        info.allSameSubject &= (key->second.subject == choice);
    }
    return info;
}

struct LookAtSelectionInfo {
    std::vector<editing::model::KeyframeRef> refs;
    bool                                     anyUnlocked{};
    bool                                     allSameTarget{true};
    float                                    firstOffsetY{0.0f};
};

LookAtSelectionInfo collectSelectedFreeKeyframes(EditorFrameContext const& ctx, std::string_view choice) {
    LookAtSelectionInfo info;
    auto const          project = ctx.state.project;
    if (!project) return info;
    for (auto const& entry : ctx.selection.keyframes()) {
        auto const it =
            std::ranges::find_if(project->cameras, [&](auto const& camera) { return camera.id == entry.trackId; });
        if (it == project->cameras.end()) continue;
        auto const key = it->keysByTick.find(entry.tick);
        if (key == it->keysByTick.end()) continue;
        if (key->second.mode != editing::model::CameraKeyframeMode::Interpolated) continue;
        if (info.refs.empty()) info.firstOffsetY = key->second.lookAtOffsetY;
        info.refs.push_back({entry.trackId, entry.tick, std::nullopt});
        info.anyUnlocked   |= !it->locked;
        info.allSameTarget &= (key->second.lookAtEnabled && key->second.lookAtTarget == choice);
    }
    return info;
}

} // namespace

std::optional<state::ViewportEntityView>
ViewportPanel::pickEntityAt(EditorFrameContext const& ctx, ImVec2 const& mouse) const {
    if (!ctx.cameraProjection) return std::nullopt;
    auto const&  matrix  = ctx.cameraProjection->viewProjection;
    double const nearW   = std::max(0.001, static_cast<double>(ctx.cameraProjection->nearClipW));
    auto const   project = [&](double x, double y, double z) -> std::optional<std::pair<ImVec2, double>> {
        ::glm::dvec4 const clip = matrix * ::glm::dvec4{x, y, z, 1.0};
        if (!std::isfinite(clip.w) || clip.w < nearW) return std::nullopt;
        double const ndcX = clip.x / clip.w;
        double const ndcY = clip.y / clip.w;
        if (!std::isfinite(ndcX) || !std::isfinite(ndcY)) return std::nullopt;
        return std::pair{
            ImVec2{
                   mVideoRect.min.x + static_cast<float>(ndcX * 0.5 + 0.5) * mVideoRect.GetWidth(),
                   mVideoRect.min.y + static_cast<float>(0.5 - ndcY * 0.5) * mVideoRect.GetHeight(),
                   },
            clip.w,
        };
    };

    std::optional<state::ViewportEntityView> best;
    double                                   bestDepth = std::numeric_limits<double>::max();
    float const                              pickSlack = std::max(kPickSlackPixels, ctx.uiMetrics.entityPickSlackPx);
    for (auto const& entity : ctx.state.viewportEntities) {
        // A screen rectangle from the feet and head points, widened to the box half width at that depth.
        auto const feet = project(entity.x, entity.y, entity.z);
        auto const head = project(entity.x, entity.y + entity.height, entity.z);
        if (!feet || !head) continue;
        float const top     = std::min(feet->first.y, head->first.y);
        float const bottom  = std::max(feet->first.y, head->first.y);
        float const halfW   = std::max(4.0f, (bottom - top) * 0.3f) + pickSlack;
        float const centerX = (feet->first.x + head->first.x) * 0.5f;
        if (mouse.x < centerX - halfW || mouse.x > centerX + halfW) continue;
        if (mouse.y < top - pickSlack || mouse.y > bottom + pickSlack) continue;
        double const depth = std::min(feet->second, head->second);
        if (depth >= bestDepth) continue;
        bestDepth = depth;
        best      = entity;
    }
    return best;
}

void ViewportPanel::pickCoordsAt(EditorFrameContext const& ctx, ImVec2 const& mouse) {
    mPickedCoords.clear();
    mPickedCoordsIsBlock   = false;
    mPendingBlockPickToken = 0;
    // The eye of the matrix the frame was drawn with; the renderer pose is only a fallback.
    std::optional<entity_menu::Vec3> eye;
    if (ctx.cameraProjection) eye = entity_menu::eyeFromViewProjection(ctx.cameraProjection->viewProjection);
    if (!eye) {
        if (auto const& camera = ctx.rendererCamera) eye = entity_menu::Vec3{camera->x, camera->y, camera->z};
    }
    if (!eye) return;
    mPickedCoords = entity_menu::formatCameraCoords(eye->x, eye->y, eye->z);
    if (ctx.cameraProjection && ctx.state.capabilities.supportsBlockRaycast) {
        auto const [ndcX, ndcY] = entity_menu::screenToNdc(
            mouse.x,
            mouse.y,
            mVideoRect.min.x,
            mVideoRect.min.y,
            mVideoRect.GetWidth(),
            mVideoRect.GetHeight()
        );
        if (auto const direction = entity_menu::unprojectDirection(ctx.cameraProjection->viewProjection, ndcX, ndcY)) {
            // Dispatch the raycast to the main thread; the popup polls the token on subsequent frames.
            mPendingBlockPickToken = ctx.vm.requestBlockPick(
                {eye->x, eye->y, eye->z},
                {static_cast<float>(direction->x), static_cast<float>(direction->y), static_cast<float>(direction->z)},
                kPickBlockDistance
            );
        }
    }
}

void ViewportPanel::drawEntityPickMenu(EditorFrameContext const& ctx) {
    float const scale  = metrics::scale();
    ImVec4      bg     = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
    bg.w              *= 0.86f;
    ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {14.0f * scale, 10.0f * scale});
    if (mEntityMenuPos.has_value()) {
        ImGui::SetNextWindowPos(*mEntityMenuPos, ImGuiCond_Appearing);
    }
    bool const open = ImGui::BeginPopup("##viewport-entity-menu");
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    if (!open) {
        mPendingBlockPickToken = 0;
        mEntityMenuPos.reset();
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10.0f * scale, 8.0f * scale});
    bool const exportActive = exporting::isExportActive(ctx.state.exportStatus.state);
    auto const item         = [](std::string const& label, entity_menu::ItemState const& state, bool selected = false) {
        bool const clicked = ImGui::MenuItem(label.c_str(), nullptr, selected, state.enabled);
        if (!state.enabled && !state.reasonKey.empty()) {
            widgets::itemTooltip(playback::i18n::lookup(state.reasonKey).c_str());
        }
        return clicked && state.enabled;
    };
    if (mPickedEntity) {
        auto const& entity = *mPickedEntity;
        ImGui::TextDisabled("%s", entityMenuLabel(entity).c_str());
        bool const following   = ctx.state.followingRecordedPlayer && ctx.state.replaySubjectChoice == entity.choice;
        bool const thirdPerson = ctx.state.followThirdPerson;
        auto const follow      = entity_menu::followState(exportActive);
        if (item(
                "playback.refactorEditor.viewport.menuFollowFirstPerson"_tr() + "##pick-follow-1p",
                follow,
                following && !thirdPerson
            )) {
            submitFollow(ctx, entity.choice);
            EditorAction action{EditorActionType::SetFollowThirdPerson};
            action.value = false;
            ctx.submitAction(std::move(action));
        }
        if (item(
                "playback.refactorEditor.viewport.menuFollowThirdPerson"_tr() + "##pick-follow-3p",
                follow,
                following && thirdPerson
            )) {
            submitFollow(ctx, entity.choice);
            EditorAction action{EditorActionType::SetFollowThirdPerson};
            action.value = true;
            ctx.submitAction(std::move(action));
        }
        ImGui::Separator();

        auto       target       = collectSelectedPersonKeyframes(ctx, entity.choice);
        auto const subjectState = entity_menu::setSubjectState({target.refs.size(), target.anyUnlocked}, exportActive);
        if (item(
                "playback.refactorEditor.viewport.menuSetSubject"_tr() + "##pick-keyframe-subject",
                subjectState,
                !target.refs.empty() && target.allSameSubject
            )) {
            if (target.refs.size() == 1) {
                EditorAction action{EditorActionType::SetKeyframeSubject};
                action.id          = target.refs[0].cameraId;
                action.tick        = target.refs[0].tick;
                action.secondaryId = entity.choice;
                ctx.submitAction(std::move(action));
            } else {
                EditorAction action{EditorActionType::SetKeyframesSubject};
                action.keyframeRefs = std::move(target.refs);
                action.secondaryId  = entity.choice;
                ctx.submitAction(std::move(action));
            }
        }
        auto       lookAtTarget = collectSelectedFreeKeyframes(ctx, entity.choice);
        auto const lookAtState =
            entity_menu::lookAtState({lookAtTarget.refs.size(), lookAtTarget.anyUnlocked}, exportActive);
        if (item(
                "playback.refactorEditor.viewport.menuLookAt"_tr() + "##pick-keyframe-lookat",
                lookAtState,
                !lookAtTarget.refs.empty() && lookAtTarget.allSameTarget
            )) {
            if (lookAtTarget.refs.size() == 1) {
                EditorAction action{EditorActionType::SetKeyframeLookAt};
                action.id          = lookAtTarget.refs[0].cameraId;
                action.tick        = lookAtTarget.refs[0].tick;
                action.value       = true;
                action.secondaryId = entity.choice;
                action.speed       = lookAtTarget.firstOffsetY;
                ctx.submitAction(std::move(action));
            } else {
                EditorAction action{EditorActionType::SetKeyframesLookAt};
                action.keyframeRefs  = std::move(lookAtTarget.refs);
                action.value         = true;
                action.secondaryId   = entity.choice;
                action.secondaryTick = 1;
                ctx.submitAction(std::move(action));
            }
        }
        ImGui::Separator();

        if (item(
                "playback.refactorEditor.viewport.menuHide"_tr() + "##pick-hide",
                entity_menu::hideState(exportActive)
            )) {
            EditorAction action{EditorActionType::SetEntityHidden};
            action.entityKeys = {entity.choice};
            action.value      = true;
            ctx.submitAction(std::move(action));
        }
        std::optional<std::string> recorderUuid;
        if (entity.choice.empty()) {
            for (auto const& player : ctx.state.replayPlayers) {
                if (player.recorder) {
                    recorderUuid = player.uuid;
                    break;
                }
            }
        }
        auto const copyId = entity_menu::resolveCopyId(entity.choice, entity.player || entity.recorder, recorderUuid);
        auto const copyLabel = copyId.kind == entity_menu::CopyIdKind::EntityId
                                 ? "playback.refactorEditor.viewport.menuCopyEntityId"_tr()
                                 : "playback.refactorEditor.viewport.menuCopyUuid"_tr();
        if (item(copyLabel + "##pick-copy-id", entity_menu::copyIdState(copyId))) {
            ImGui::SetClipboardText(copyId.text.c_str());
        }
        if (!copyId.text.empty()) widgets::itemTooltip(copyId.text.c_str());
    } else {
        if (mPendingBlockPickToken != 0) {
            auto const result = ctx.vm.pollBlockPick(mPendingBlockPickToken);
            using PickState = decltype(result.state);
            if (result.state != PickState::Pending) {
                mPendingBlockPickToken = 0;
                if (result.state == PickState::Hit) {
                    mPickedCoords =
                        entity_menu::formatBlockCoords(result.blockPos[0], result.blockPos[1], result.blockPos[2]);
                    mPickedCoordsIsBlock = true;
                }
            }
        }
        std::string const&           blocked = ctx.ui.timelineCapabilities.addCameraKeyframeBlockedReason;
        entity_menu::ItemState const addState{blocked.empty(), {}};
        if (item("playback.refactorEditor.viewport.menuAddKeyframeHere"_tr() + "##pick-add-key", addState)) {
            ctx.dispatch(state::editor::actions::AddCameraKeyframeAtPlayhead{});
        }
        if (!blocked.empty()) widgets::itemTooltip(blocked.c_str());
        std::string const            coordsLabel = mPickedCoordsIsBlock
                                                     ? "playback.refactorEditor.viewport.menuCopyCoords"_tr()
                                                     : "playback.refactorEditor.viewport.menuCopyCameraCoords"_tr();
        entity_menu::ItemState const coordsState{!mPickedCoords.empty(), {}};
        if (item(coordsLabel + "##pick-copy-coords", coordsState)) ImGui::SetClipboardText(mPickedCoords.c_str());
        if (!mPickedCoords.empty()) widgets::itemTooltip(mPickedCoords.c_str());
    }
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

static void
drawGuidesInFrame(ImDrawList* drawList, core::ui::guides::GuideSet const& guides, core::ui::guides::Box const& frame);

void ViewportPanel::draw(EditorFrameContext const& ctx, bool maximized) {
    bool const compact = ctx.uiMetrics.isCompact();

    bool const   overlayPassthrough = !mGameTexture && playback::ui::traits().usesOverlayViewport;
    ImVec2 const sceneSize          = ImGui::GetContentRegionAvail();
    ImDrawList*  drawList           = ImGui::GetWindowDrawList();
    ImVec2 const sceneMin           = ImGui::GetCursorScreenPos();
    ImVec2 const sceneMax{sceneMin.x + sceneSize.x, sceneMin.y + sceneSize.y};

    // Compact passthrough projects and picks against the entire live framebuffer.
    bool const                  fullScene = compact && overlayPassthrough;
    core::ui::guides::Box const scene{
        {sceneMin.x, sceneMin.y},
        {sceneMax.x, sceneMax.y}
    };
    auto const   frame = fullScene ? scene : core::ui::guides::fitAspect(scene, ctx.ui.videoAspectRatio);
    ImVec2 const videoMin(frame.min.x, frame.min.y);
    ImVec2 const videoMax(frame.max.x, frame.max.y);
    ImVec2 const videoSize(frame.width(), frame.height());
    mVideoRect = {videoMin, videoMax};

    if (!overlayPassthrough) {
        drawList->AddRectFilled(sceneMin, sceneMax, theme::kViewportBg);
    } else if (!fullScene) {
        ImU32 const matteColour = theme::kViewportBg;
        if (videoMin.y > sceneMin.y) {
            drawList->AddRectFilled({sceneMin.x, sceneMin.y}, {sceneMax.x, videoMin.y}, matteColour);
        }
        if (sceneMax.y > videoMax.y) {
            drawList->AddRectFilled({sceneMin.x, videoMax.y}, {sceneMax.x, sceneMax.y}, matteColour);
        }
        if (videoMin.x > sceneMin.x) {
            drawList->AddRectFilled({sceneMin.x, videoMin.y}, {videoMin.x, videoMax.y}, matteColour);
        }
        if (sceneMax.x > videoMax.x) {
            drawList->AddRectFilled({videoMax.x, videoMin.y}, {sceneMax.x, videoMax.y}, matteColour);
        }
    }

    bool const exportActive = exporting::isExportActive(ctx.state.exportStatus.state);
    if (mGameTexture) {
        drawList->AddImage(ImTextureRef(mGameTexture), videoMin, videoMax);
    }
    if ((mGameTexture || overlayPassthrough) && videoSize.x > 0.0f && videoSize.y > 0.0f) {
        mCameraPath.draw(ctx, mVideoRect, drawList);
        // Guides live only on this window's draw list, which the export capture never sees; while an export runs they
        // are skipped as well so the preview matches the frames being written.
        if (ctx.ui.compositionGuides.any() && !exportActive) {
            if (fullScene) {
                auto const guideFrame = core::ui::guides::fitAspect(scene, ctx.ui.videoAspectRatio);
                drawGuidesInFrame(drawList, ctx.ui.compositionGuides, guideFrame);
            } else {
                drawCompositionGuides(drawList, ctx.ui.compositionGuides);
            }
        }
    } else {
        mCameraPath.clear();
    }
    if (!fullScene) {
        // Neutral 1px frame: the accent blue is reserved for selection state elsewhere in the editor.
        // Only draw edges that are inset from the scene rect so flush sides do not double up against the menu bar,
        // ##DesktopTransportBar top line, or ##DetailsSplitter.
        bool const  drawTop    = videoMin.y > sceneMin.y + 0.5f;
        bool const  drawBottom = sceneMax.y > videoMax.y + 0.5f;
        bool const  drawLeft   = videoMin.x > sceneMin.x + 0.5f;
        bool const  drawRight  = sceneMax.x > videoMax.x + 0.5f;
        float const left       = std::floor(videoMin.x);
        float const top        = std::floor(videoMin.y);
        float const right      = std::floor(videoMax.x);
        float const bottom     = std::floor(videoMax.y);
        if (right > left && bottom > top) {
            if (drawTop) {
                drawList->AddRectFilled({left, top}, {right, top + 1.0f}, theme::kBorder);
            }
            if (drawBottom) {
                drawList->AddRectFilled({left, bottom - 1.0f}, {right, bottom}, theme::kBorder);
            }
            float const vTop    = drawTop ? top + 1.0f : top;
            float const vBottom = drawBottom ? bottom - 1.0f : bottom;
            if (vBottom > vTop) {
                if (drawLeft) {
                    drawList->AddRectFilled({left, vTop}, {left + 1.0f, vBottom}, theme::kBorder);
                }
                if (drawRight) {
                    drawList->AddRectFilled({right - 1.0f, vTop}, {right, vBottom}, theme::kBorder);
                }
            }
        }
    }
    ImGui::SetCursorScreenPos(videoMin);
    // The floating transport overlaps this hit box; without this it would keep the hover id.
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##viewport-video", videoSize);
    bool const thirdPersonOrbitActive =
        ctx.state.editorVisible && ctx.state.followingRecordedPlayer && ctx.state.followThirdPerson && !exportActive;
    if (thirdPersonOrbitActive) {
        if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            ImVec2 const delta = ImGui::GetIO().MouseDelta;
            if (delta.x != 0.0f || delta.y != 0.0f) {
                constexpr float kOrbitDegreesPerPixel = 0.35f;
                ctx.dispatch(
                    state::editor::actions::AdjustThirdPersonOrbit{
                        delta.x * kOrbitDegreesPerPixel,
                        delta.y * kOrbitDegreesPerPixel,
                        0.0f
                    }
                );
            }
        }
        if (ImGui::IsItemHovered()) {
            float const wheel = ImGui::GetIO().MouseWheel;
            if (wheel != 0.0f) {
                ctx.dispatch(state::editor::actions::AdjustThirdPersonOrbit{0.0f, 0.0f, -wheel * 0.5f});
            }
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
                ctx.dispatch(state::editor::actions::ResetThirdPersonOrbit{});
            }
        }
        if (ctx.gesture.pinchActive && ctx.gesture.pinchCenterX >= mVideoRect.min.x
            && ctx.gesture.pinchCenterX <= mVideoRect.max.x && ctx.gesture.pinchCenterY >= mVideoRect.min.y
            && ctx.gesture.pinchCenterY <= mVideoRect.max.y) {
            ctx.dispatch(
                state::editor::actions::AdjustThirdPersonOrbit{0.0f, 0.0f, (1.0f - ctx.gesture.pinchScaleDelta) * 5.0f}
            );
        }
    }
    bool const dragFreeCamLookActive = ctx.uiMetrics.isTouch() && !overlayPassthrough && ctx.state.editorVisible
                                    && !ctx.state.followingRecordedPlayer && !exportActive;
    if (dragFreeCamLookActive && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)
        && !ctx.gesture.pinchActive && !ctx.gesture.twoFingerPanActive) {
        ImVec2 const delta = ImGui::GetIO().MouseDelta;
        if (delta.x != 0.0f || delta.y != 0.0f) {
            float const degPerPx =
                core::camera::touchLookDegreesPerPixel(ctx.uiMetrics.isTouch() ? ctx.uiMetrics.dpiScale : 1.0f);
            ctx.dispatch(
                state::editor::actions::AdjustFreeCamera{0.0f, 0.0f, 0.0f, delta.x * degPerPx, delta.y * degPerPx}
            );
        }
    }
    struct RmbRollState {
        ImGuiID ownerId{0};
        bool    active{false};
        ImVec2  pressPos{};
    };
    static thread_local RmbRollState sRmbRoll{};
    ImGuiID const                    videoId   = ImGui::GetItemID();
    ImGuiIO const&                   io        = ImGui::GetIO();
    bool const                       popupOpen = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    bool const                       rmbRollEligible =
        ctx.state.editorVisible && !ctx.state.followingRecordedPlayer && !exportActive
        && ctx.state.capabilities.supportsCameraRoll && !overlayPassthrough && !ctx.uiMetrics.isTouch()
        && ctx.ui.activeModal == state::editor::EditorModal::None && !ctx.ui.tickInput.open && !popupOpen
        && !io.WantTextInput;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Right) && sRmbRoll.ownerId != 0 && sRmbRoll.ownerId != videoId) {
        sRmbRoll = {};
    }
    if (rmbRollEligible && ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        sRmbRoll = {videoId, false, io.MouseClickedPos[ImGuiMouseButton_Right]};
    }
    bool wasRollingWithRightMouse = false;
    if (sRmbRoll.ownerId == videoId) {
        if (!rmbRollEligible) {
            sRmbRoll = {};
        } else if (ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
            float const dragX = io.MousePos.x - sRmbRoll.pressPos.x;
            float const dragY = io.MousePos.y - sRmbRoll.pressPos.y;
            if (!sRmbRoll.active && std::abs(dragX) >= 3.0f && std::abs(dragX) >= std::abs(dragY)) {
                sRmbRoll.active = true;
            }
            if (sRmbRoll.active && io.MouseDelta.x != 0.0f) {
                float const rollDegPerPx = io.KeyAlt ? 0.0625f : 0.25f;
                ctx.dispatch(state::editor::actions::AdjustFreeCamera{.deltaRoll = io.MouseDelta.x * rollDegPerPx});
            }
        } else {
            wasRollingWithRightMouse = sRmbRoll.active;
            sRmbRoll                 = {};
        }
    }
    // Left click hands the mouse to the game (or orbits in 3P follow mode); a right click without a drag or a touch
    // long-press picks whatever entity or block is under the pointer.
    ImVec2 const rmbDrag          = ImGui::GetMouseDragDelta(ImGuiMouseButton_Right, 0.0f);
    bool const   rightClickNoDrag = !wasRollingWithRightMouse && ImGui::IsItemHovered()
                               && ImGui::IsMouseReleased(ImGuiMouseButton_Right)
                               && std::abs(rmbDrag.x) < 3.0f && std::abs(rmbDrag.y) < 3.0f;
    bool const longPressedVideo = core::ui::shouldTriggerViewportLongPress(
        ctx.gesture,
        ImGui::IsItemHovered() || ImGui::IsItemActive(),
        overlayPassthrough,
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId),
        mVideoRect.min.x,
        mVideoRect.min.y,
        mVideoRect.max.x,
        mVideoRect.max.y
    );
    if (ctx.state.replayVisible && (mGameTexture || overlayPassthrough) && (rightClickNoDrag || longPressedVideo)) {
        ImVec2 const pickPos =
            longPressedVideo ? ImVec2{ctx.gesture.longPressX, ctx.gesture.longPressY} : ImGui::GetMousePos();
        mPickedEntity = pickEntityAt(ctx, pickPos);
        if (mPickedEntity) {
            mPendingBlockPickToken = 0;
        } else {
            pickCoordsAt(ctx, pickPos);
        }
        mEntityMenuPos = pickPos;
        ImGui::OpenPopup("##viewport-entity-menu");
    }
    drawEntityPickMenu(ctx);

    mOverlayRect = {};
    if (ctx.ui.infoOverlayVisible) drawInfoOverlay(ctx, videoMin, drawList);
    if (maximized) drawFloatingTransport(ctx, sceneMin, sceneMax);
}

void ViewportPanel::drawCompositionGuides(ImDrawList* drawList, core::ui::guides::GuideSet const& guides) const {
    core::ui::guides::Box const frame{
        {mVideoRect.min.x, mVideoRect.min.y},
        {mVideoRect.max.x, mVideoRect.max.y}
    };
    drawGuidesInFrame(drawList, guides, frame);
}

static void
drawGuidesInFrame(ImDrawList* drawList, core::ui::guides::GuideSet const& guides, core::ui::guides::Box const& frame) {
    auto const geometry = core::ui::guides::buildGuides(frame, guides);
    // Thin white over a wider dark stroke so the guides read on both bright and dark scenes.
    float const line   = std::max(1.0f, std::round(metrics::scale()));
    float const halo   = line + 2.0f;
    ImU32 const stroke = IM_COL32(0xff, 0xff, 0xff, 0x8c);
    ImU32 const shadow = IM_COL32(0x00, 0x00, 0x00, 0x66);
    auto const  snap = [](core::ui::guides::Point p) { return ImVec2{std::floor(p.x) + 0.5f, std::floor(p.y) + 0.5f}; };

    drawList->PushClipRect({frame.min.x, frame.min.y}, {frame.max.x, frame.max.y}, true);
    for (auto const [colour, thickness] : {
             std::pair{shadow, halo},
             std::pair{stroke, line}
    }) {
        for (auto const& segment : geometry.lines)
            drawList->AddLine(snap(segment.a), snap(segment.b), colour, thickness);
        for (auto const& box : geometry.frames)
            drawList->AddRect(snap(box.min), snap(box.max), colour, 0.0f, 0, thickness);
    }
    drawList->PopClipRect();
}

void ViewportPanel::drawInfoOverlay(EditorFrameContext const& ctx, ImVec2 const& videoMin, ImDrawList* drawList) const {
    // Read the main-thread-published camera state instead of sampling the timeline on the render thread.
    // Otherwise fall back to the pose the frame was drawn with; the view-projection comes first because the renderer
    // pose keeps the camera's FOV field rather than the projection the frame used.
    std::optional<keyframe::CameraRenderState> drawn;
    bool const                                 useTimelineSample =
        ctx.state.timelinePreviewActive && !(ctx.ui.viewportMaximized && !ctx.ui.autoPreviewEnabled);
    if (ctx.state.cameraTimeline && !ctx.state.followingRecordedPlayer && !ctx.state.previewFreeView
        && useTimelineSample) {
        if (!ctx.state.paused && ctx.cameraProjection && ctx.cameraProjection->sampledState) {
            drawn = ctx.cameraProjection->sampledState;
        } else if (ctx.state.sampledCameraState) {
            drawn = ctx.state.sampledCameraState;
        }
    }
    if (!drawn && ctx.cameraProjection)
        drawn = entity_menu::poseFromViewProjection(ctx.cameraProjection->viewProjection);
    if (!drawn) drawn = ctx.rendererCamera;
    if (!drawn) return;

    auto const& pose = *drawn;
    char        position[64]{};
    char        rotation[64]{};
    char        lens[64]{};
    std::snprintf(
        position,
        sizeof(position),
        "%s  %.2f, %.2f, %.2f",
        "playback.refactorEditor.viewport.position"_tr().c_str(),
        pose.x,
        pose.y,
        pose.z
    );
    std::snprintf(
        rotation,
        sizeof(rotation),
        "%s  %.2f / %.2f",
        "playback.refactorEditor.viewport.rotation"_tr().c_str(),
        pose.yaw,
        pose.pitch
    );
    std::snprintf(
        lens,
        sizeof(lens),
        "%s",
        "playback.refactorEditor.viewport.lensOverlay"_tr(pose.fov, ctx.state.currentTick).c_str()
    );

    float const scale    = metrics::scale();
    float const fontSize = ImGui::GetFontSize();
    float const padX     = std::round(11.0f * scale);
    float const padY     = std::round(8.0f * scale);
    float const offset   = std::round(12.0f * scale);
    float const lineGap  = std::round(4.0f * scale);
    float const lineY    = fontSize + lineGap;
    float const widest =
        std::max({ImGui::CalcTextSize(position).x, ImGui::CalcTextSize(rotation).x, ImGui::CalcTextSize(lens).x});
    float const boxW = std::ceil(widest) + padX * 2.0f;
    float const boxH = padY * 2.0f + lineY * 2.0f + fontSize;
    ImVec2      boxMin{videoMin.x + offset, videoMin.y + offset};
    if (ctx.uiMetrics.isCompact()) {
        float const           dp       = ctx.uiMetrics.dpiScale;
        core::ui::RectF const safeRect = core::ui::computeSafeRect(ctx.displayMetrics);
        float const           topChromeH =
            std::max(ctx.uiMetrics.controlHeightPx, std::round((ctx.uiMetrics.isTouch() ? 44.0f : 38.0f) * dp));
        float const minTopY  = safeRect.y + std::round(8.0f * dp) + topChromeH + std::round(10.0f * dp);
        float const minLeftX = safeRect.x + std::round(12.0f * dp);
        boxMin.x             = std::max(videoMin.x + offset, minLeftX);
        boxMin.y             = std::max(videoMin.y + offset, minTopY);
        if (mVideoRect.max.y > mVideoRect.min.y) {
            boxMin.y = std::min(boxMin.y, std::max(mVideoRect.min.y, mVideoRect.max.y - boxH - padY));
        }
    }
    float const  rounding = theme::kFrameRounding * scale;
    ImVec2 const boxMax{boxMin.x + boxW, boxMin.y + boxH};
    drawList->AddRectFilled(boxMin, boxMax, theme::kOverlayBg, rounding);
    drawList->AddRect(boxMin, boxMax, theme::kBorder, rounding);
    drawList->AddText({boxMin.x + padX, boxMin.y + padY}, theme::kText, position);
    drawList->AddText({boxMin.x + padX, boxMin.y + padY + lineY}, theme::kText, rotation);
    drawList->AddText({boxMin.x + padX, boxMin.y + padY + lineY * 2.0f}, theme::kTextDim, lens);
}

void ViewportPanel::drawFloatingTransport(
    EditorFrameContext const& ctx,
    ImVec2 const&             sceneMin,
    ImVec2 const&             sceneMax
) {
    auto const&   state        = ctx.state;
    float const   unit         = metrics::iconButton();
    constexpr int kButtons     = 6;
    float const   scale        = metrics::scale();
    float const   padLeft      = std::round(18.0f * scale);
    float const   padRight     = std::round(14.0f * scale);
    float const   padY         = std::round(8.0f * scale);
    float const   sectionGap   = std::round(14.0f * scale);
    float const   gap          = std::round(4.0f * scale);
    float const   bottomMargin = std::round(18.0f * scale);

    std::string const timecode = widgets::formatTick(state.currentTick) + " / " + widgets::formatTick(state.totalTicks);
    float const       textWidth    = ImGui::CalcTextSize(timecode.c_str()).x;
    float const       buttonsWidth = unit * kButtons + gap * (kButtons - 1);
    float const       capsuleW     = padLeft + textWidth + sectionGap + buttonsWidth + padRight;
    float const       capsuleH     = unit + padY * 2.0f;
    ImVec2 const      capsuleMin{
        sceneMin.x + (sceneMax.x - sceneMin.x - capsuleW) * 0.5f,
        sceneMax.y - capsuleH - bottomMargin
    };
    ImVec2 const capsuleMax{capsuleMin.x + capsuleW, capsuleMin.y + capsuleH};
    // Published to the mouse hook so a click here stays with ImGui instead of grabbing the game camera.
    mOverlayRect = {capsuleMin, capsuleMax};

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(capsuleMin, capsuleMax, theme::kOverlayBg, capsuleH * 0.5f);
    drawList->AddRect(capsuleMin, capsuleMax, theme::kBorder, capsuleH * 0.5f);
    drawList->AddText(
        {capsuleMin.x + padLeft, capsuleMin.y + widgets::textOffsetInBox(capsuleH, timecode.c_str())},
        theme::kTextDim,
        timecode.c_str()
    );

    float const startX = capsuleMin.x + padLeft + textWidth + sectionGap;
    float const y      = capsuleMin.y + padY;
    using widgets::VectorIcon;
    auto const button = [&](char const* id, int index, VectorIcon icon, std::string const& tooltip) {
        ImGui::SetCursorScreenPos({startX + (unit + gap) * static_cast<float>(index), y});
        return widgets::vectorIconButton(id, icon, tooltip.c_str());
    };

    if (button("##fv-start", 0, VectorIcon::SkipStart, "playback.refactorEditor.timeline.skipToStart"_tr())) {
        ctx.dispatch(
            state::editor::actions::SeekTo{state::editing::TimelineNavigation::resolveSmartEdgeTick(
                state.currentTick,
                state.totalTicks,
                ctx.ui.exportUi.startTick.value_or(-1),
                ctx.ui.exportUi.endTick.value_or(-1),
                false
            )}
        );
    }
    if (button("##fv-back", 1, VectorIcon::StepBack, "playback.refactorEditor.timeline.previousTick"_tr())) {
        ctx.dispatch(state::editor::actions::SeekRelative{-1});
    }
    if (button(
            "##fv-play",
            2,
            state.paused ? VectorIcon::Play : VectorIcon::Pause,
            state.paused ? "playback.refactorEditor.timeline.play"_tr() : "playback.refactorEditor.timeline.pause"_tr()
        ))
        ctx.submitAction({EditorActionType::TogglePause});
    if (button("##fv-forward", 3, VectorIcon::StepForward, "playback.refactorEditor.timeline.nextTick"_tr())) {
        ctx.dispatch(state::editor::actions::SeekRelative{1});
    }
    if (button("##fv-end", 4, VectorIcon::SkipEnd, "playback.refactorEditor.timeline.skipToEnd"_tr())) {
        ctx.dispatch(
            state::editor::actions::SeekTo{state::editing::TimelineNavigation::resolveSmartEdgeTick(
                state.currentTick,
                state.totalTicks,
                ctx.ui.exportUi.startTick.value_or(-1),
                ctx.ui.exportUi.endTick.value_or(-1),
                true
            )}
        );
    }
    if (button("##fv-restore", 5, VectorIcon::Restore, "playback.refactorEditor.timeline.restore"_tr())) {
        ctx.dispatch(state::editor::actions::ToggleViewportMaximized{});
    }
}

void ViewportPanel::setGameTexture(ImTextureID texture) { mGameTexture = texture; }

} // namespace playback::editor::ui

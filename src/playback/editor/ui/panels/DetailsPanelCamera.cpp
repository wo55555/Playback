#include "DetailsPanel.h"
#include "DetailsPanelInternal.h"
#include "RotationCommit.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PlayerPicker.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/keyframe/SpeedTimelineEvaluator.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {
using namespace playback::state;
using namespace playback::i18n::literals;
using namespace details_detail;

namespace {

template <typename T>
T const* findById(std::vector<T> const& values, std::string const& id) {
    auto const it = std::find_if(values.begin(), values.end(), [&id](T const& value) { return value.id == id; });
    return it == values.end() ? nullptr : &*it;
}

bool hasHealableClipCuts(
    state::editing::model::EditorStateExt const&               project,
    std::vector<state::editing::model::SelectedClipCut> const& cuts,
    int                                                        totalTicks
) {
    if (totalTicks <= 0 || cuts.empty()) return false;
    for (auto const& cut : cuts) {
        auto const* cam = findById(project.cameras, cut.cameraId);
        if (!cam || cam->locked) continue;
        if (cut.isGap()) {
            int const gIn  = std::clamp(cut.startTick, 0, totalTicks);
            int const gOut = std::clamp(cut.endTick, 0, totalTicks);
            if (gOut <= gIn) continue;
            bool const overlaps = std::ranges::any_of(cam->clips, [&](state::editing::model::Clip const& c) {
                return c.inTick < gOut && c.outTick > gIn;
            });
            if (!overlaps) return true;
        } else if (cut.isSeam()) {
            std::optional<size_t> leftIdx;
            std::optional<size_t> rightIdx;
            for (size_t i = 0; i < cam->clips.size(); ++i) {
                auto const& clip = cam->clips[i];
                if (clip.inTick >= clip.outTick) continue;
                if (clip.outTick == cut.startTick) leftIdx = i;
                if (clip.inTick == cut.startTick) rightIdx = i;
            }
            if (leftIdx && rightIdx && *leftIdx != *rightIdx && !cam->clips[*leftIdx].locked
                && !cam->clips[*rightIdx].locked) {
                return true;
            }
        }
    }
    return false;
}

std::string keyframeModeName(state::editing::model::CameraKeyframeMode mode) {
    using Mode = state::editing::model::CameraKeyframeMode;
    switch (mode) {
    case Mode::FirstPerson:
        return "playback.refactorEditor.details.lensModeType.firstPerson"_tr();
    case Mode::ThirdPerson:
        return "playback.refactorEditor.details.lensModeType.thirdPerson"_tr();
    case Mode::Interpolated:
    default:
        return "playback.refactorEditor.details.lensModeType.interpolated"_tr();
    }
}

std::string lensModeChipLabel(state::editing::model::CameraKeyframeMode mode) {
    using Mode = state::editing::model::CameraKeyframeMode;
    switch (mode) {
    case Mode::FirstPerson:
        return "playback.refactorEditor.details.lensModeChip.firstPerson"_tr();
    case Mode::ThirdPerson:
        return "playback.refactorEditor.details.lensModeChip.thirdPerson"_tr();
    case Mode::Interpolated:
    default:
        return "playback.refactorEditor.details.lensModeChip.interpolated"_tr();
    }
}

std::string keyframeShortModeLabel(state::editing::model::CameraKeyframe const& key) {
    using Mode = state::editing::model::CameraKeyframeMode;
    switch (key.mode) {
    case Mode::FirstPerson:
        return "1P";
    case Mode::ThirdPerson:
        return key.thirdPersonCustom ? "3P+" : "3P";
    case Mode::Interpolated:
    default:
        return "playback.refactorEditor.details.lensModeChip.interpolated"_tr();
    }
}

template <typename OnSelectFn>
void drawLensModeChips(char const* idPrefix, std::optional<int> activeMode, bool mixed, OnSelectFn&& onSelect) {
    std::array<std::string, 3> const labelStrings{
        lensModeChipLabel(state::editing::model::CameraKeyframeMode::Interpolated),
        lensModeChipLabel(state::editing::model::CameraKeyframeMode::FirstPerson),
        lensModeChipLabel(state::editing::model::CameraKeyframeMode::ThirdPerson),
    };
    std::array<char const*, 3> const labels{
        labelStrings[0].c_str(),
        labelStrings[1].c_str(),
        labelStrings[2].c_str(),
    };
    int const activeIndex = (!mixed && activeMode) ? *activeMode : -1;
    int const picked      = property::segmentedControl(idPrefix, labels.data(), 3, activeIndex);
    if (picked >= 0) {
        onSelect(picked);
    }
}

template <typename OnSelectFn>
void drawThirdPersonStyleChips(char const* idPrefix, std::optional<bool> isCustom, bool mixed, OnSelectFn&& onSelect) {
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.thirdPersonStyle"_tr().c_str());
    if (mixed) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.mixed"_tr().c_str());
    }
    std::string const                vanillaLabel = "playback.refactorEditor.details.thirdPersonVanilla"_tr();
    std::string const                customLabel  = "playback.refactorEditor.details.thirdPersonCustomOrbit"_tr();
    std::array<char const*, 2> const labels{vanillaLabel.c_str(), customLabel.c_str()};
    int const                        activeIndex = (!mixed && isCustom) ? (*isCustom ? 1 : 0) : -1;
    int const                        picked      = property::segmentedControl(idPrefix, labels.data(), 2, activeIndex);
    if (picked == 0) {
        onSelect(false);
    } else if (picked == 1) {
        onSelect(true);
    }
}

bool drawTargetDropdownButton(char const* id, char const* label, char const* icon) {
    float const  scale    = metrics::scale();
    float const  height   = metrics::iconButton();
    float const  width    = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const  padX     = 8.0f * scale;
    float const  iconBox  = icon ? metrics::iconGlyph() : 0.0f;
    float const  caretW   = height * 0.5f;
    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    bool const   clicked  = ImGui::InvisibleButton(id, {width, height});
    bool const   hovered  = ImGui::IsItemHovered();
    bool const   held     = ImGui::IsItemActive();
    auto*        drawList = ImGui::GetWindowDrawList();
    ImU32 const  fill     = held ? theme::kInputBgActive : hovered ? theme::kInputBgHover : theme::kInputBg;
    ImU32 const  border   = (hovered || held) ? theme::kButtonBorder : theme::kFineDivider;
    float const  rounding = theme::kButtonRounding * scale;
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, fill, rounding);
    drawList->AddRect(origin, {origin.x + width, origin.y + height}, border, rounding, 0, 1.0f);

    ImU32 const  textColor  = theme::kText;
    ImU32 const  iconColor  = hovered ? theme::kIconHighlight : theme::kIconInactive;
    float const  textStartX = origin.x + padX + (icon ? iconBox + padX * 0.5f : 0.0f);
    float const  textMaxX   = std::max(textStartX, origin.x + width - padX - caretW - padX * 0.5f);
    ImVec2 const textPos{textStartX, widgets::textYForCentre(origin.y + height * 0.5f, label)};
    if (icon) {
        widgets::drawIconAtCentre(
            drawList,
            icon,
            {origin.x + padX + iconBox * 0.5f, origin.y + height * 0.5f},
            iconColor
        );
    }
    drawList->PushClipRect({textStartX, origin.y}, {textMaxX, origin.y + height}, true);
    drawList->AddText(textPos, textColor, label);
    drawList->PopClipRect();
    if (hovered && ImGui::CalcTextSize(label).x > (textMaxX - textStartX)) {
        widgets::hoverTooltip(label);
    }

    float const  stroke = std::max(1.5f, height * 0.045f);
    ImVec2 const c{origin.x + width - padX - caretW * 0.5f, origin.y + height * 0.5f};
    float const  w = height * 0.11f;
    drawList->AddLine({c.x - w, c.y - w * 0.5f}, {c.x, c.y + w * 0.5f}, iconColor, stroke);
    drawList->AddLine({c.x, c.y + w * 0.5f}, {c.x + w, c.y - w * 0.5f}, iconColor, stroke);
    return clicked;
}

template <typename OnPickFn>
void drawCompactSubjectPicker(
    char const*               idPrefix,
    EditorFrameContext const& ctx,
    char const*               label,
    std::string const&        currentUuid,
    bool                      mixed,
    OnPickFn&&                onPick
) {
    ImGui::PushID(idPrefix);
    ImGui::TextDisabled("%s", label);
    std::string const displayLabel =
        mixed ? "playback.refactorEditor.details.mixed"_tr()
              : playerSubjectLabel(
                    ctx.state.replayPlayers,
                    ctx.state.replayEntities,
                    currentUuid,
                    currentUuid == ctx.state.replaySubjectChoice ? ctx.state.replaySubjectLabel : std::string_view{}
                );
    std::string const popupId = std::string("##") + idPrefix + "-popup";
    if (drawTargetDropdownButton("##target-btn", displayLabel.c_str(), ICON_USER)) {
        widgets::openAnchoredPopup(popupId.c_str());
    }
    PlayerPickerResult picked;
    if (drawPlayerPicker(
            popupId.c_str(),
            PlayerPickerMode::SegmentSubject,
            ctx.state.replayPlayers,
            ctx.state.replayEntities,
            currentUuid,
            false,
            picked,
            mixed,
            currentUuid == ctx.state.replaySubjectChoice ? ctx.state.replaySubjectLabel : std::string_view{}
        )
        && (mixed || picked.uuid != currentUuid)) {
        onPick(std::move(picked.uuid));
    }

    float const       scale        = metrics::scale();
    float const       gap          = 4.0f * scale;
    float const       availW       = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const       halfW        = (availW - gap) * 0.5f;
    std::string const followChoice = ctx.state.replaySubjectChoice;
    std::string const followLabel  = playerSubjectLabel(
        ctx.state.replayPlayers,
        ctx.state.replayEntities,
        followChoice,
        ctx.state.replaySubjectLabel
    );
    if (property::choiceChip(
            ("playback.refactorEditor.playerPicker.recorder"_tr() + "##quick-recorder").c_str(),
            !mixed && currentUuid.empty(),
            std::floor(halfW)
        )
        && (mixed || !currentUuid.empty())) {
        onPick(std::string{});
    }
    ImGui::SameLine(0.0f, gap);
    if (property::choiceChip(
            ("playback.refactorEditor.details.currentFollowChip"_tr() + "##quick-follow").c_str(),
            false,
            -1.0f
        )
        && (mixed || currentUuid != followChoice)) {
        onPick(followChoice);
    }
    widgets::itemTooltip("playback.refactorEditor.details.currentFollowTooltip"_tr(followLabel).c_str());
    ImGui::PopID();
}

float keyframeLabelWidth() {
    return measureLabelColumn({
        "playback.refactorEditor.inspector.keyframeTick"_tr(),
        "playback.refactorEditor.details.lensMode"_tr(),
        "playback.refactorEditor.details.position"_tr(),
        "playback.refactorEditor.details.rotation"_tr(),
        "playback.refactorEditor.details.fov"_tr(),
        "playback.refactorEditor.details.fovLabel"_tr(),
        "playback.refactorEditor.details.interpolation"_tr(),
        "playback.refactorEditor.details.thirdPersonDistance"_tr(),
        "playback.refactorEditor.details.thirdPersonOffset"_tr(),
        "playback.refactorEditor.details.lookAtOffsetY"_tr(),
        "playback.refactorEditor.details.bezierControl1"_tr(),
        "playback.refactorEditor.details.bezierControl2"_tr(),
    });
}

template <int N>
struct VecDraft {
    std::string          cameraId;
    int                  tick{-1};
    bool                 active{false};
    std::array<float, N> values{};

    [[nodiscard]] bool matches(std::string const& camId, int t) const noexcept {
        return active && tick == t && cameraId == camId;
    }

    void set(std::string const& camId, int t, float const (&src)[N]) {
        cameraId = camId;
        tick     = t;
        active   = true;
        for (int i = 0; i < N; ++i) values[i] = src[i];
    }

    void clear() noexcept {
        active = false;
        cameraId.clear();
        tick = -1;
    }
};

VecDraft<3> sPositionDraft;
VecDraft<2> sRotationDraft;
VecDraft<3> sThirdPersonOffsetDraft;
VecDraft<2> sThirdPersonRotationDraft;

void clearTransformDrafts() noexcept {
    sPositionDraft.clear();
    sRotationDraft.clear();
    sThirdPersonOffsetDraft.clear();
    sThirdPersonRotationDraft.clear();
}

void drawMixedCutsFooter(
    EditorFrameContext const&                              ctx,
    std::vector<state::editing::model::KeyframeRef> const& refs,
    size_t                                                 keyframeCount,
    bool                                                   anySelectedKeyframeUnlocked
) {
    auto const&  selection = ctx.selection;
    size_t const cutCount  = selection.clipCutCount();
    bool const   canHealCuts =
        ctx.state.project
        && hasHealableClipCuts(*ctx.state.project, selection.clipCuts(), ctx.state.project->totalTicks);
    if (property::actionButton(
            "playback.refactorEditor.details.mergeCutsKeepKeys"_tr(cutCount).c_str(),
            canHealCuts,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        EditorAction action{EditorActionType::HealClipCuts};
        action.clipCuts = selection.clipCuts();
        ctx.submitAction(std::move(action));
        ctx.selection.setKeyframes(selection.keyframes());
    }
    if (property::actionButton(
            "playback.refactorEditor.details.deleteKeysAndMergeCuts"_tr(keyframeCount).c_str(),
            canHealCuts || anySelectedKeyframeUnlocked,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::HealClipCuts};
        action.clipCuts     = selection.clipCuts();
        action.keyframeRefs = refs;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.mixedBoxHint"_tr().c_str());
    ImGui::PopTextWrapPos();
}

void drawInlineStatusPills(std::span<std::pair<std::string, ImU32> const> pills) {
    if (pills.empty()) return;
    float const   scale    = metrics::scale();
    float const   gap      = 4.0f * scale;
    ImFont* const font     = ImGui::GetFont();
    float const   fontSize = std::max(10.0f, std::round(ImGui::GetFontSize() * 0.84f));
    float const   padX     = 6.0f * scale;
    float const   totalW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float         usedW    = 0.0f;

    for (auto const& [text, color] : pills) {
        if (text.empty()) continue;
        float const estW = std::ceil(font->CalcTextSizeA(fontSize, 1e6f, 0.0f, text.c_str()).x + padX * 2.0f);
        if (usedW > 0.0f && usedW + gap + estW <= totalW) {
            ImGui::SameLine(0.0f, gap);
            usedW += gap;
        } else if (usedW > 0.0f) {
            usedW = 0.0f;
        }
        property::statusPill(text.c_str(), color);
        usedW += estW;
    }
}

template <typename OnClickFn>
void drawDirectLensButtons(char const* idPrefix, char const* hintText, OnClickFn&& onClick) {
    float const scale  = metrics::scale();
    float const gap    = 4.0f * scale;
    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float const btnW   = (availW - gap * 2.0f) / 3.0f;
    float const height = std::round(ImGui::GetFontSize() + 8.0f * scale);

    ImGui::PushID(idPrefix);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, theme::kButtonRounding * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.0f * scale, 2.0f * scale});
    ImGui::PushStyleColor(ImGuiCol_Button, theme::kButton);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonBorder);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kIconActive);

    for (int index = 0; index < 3; ++index) {
        if (index > 0) ImGui::SameLine(0.0f, gap);
        auto const  value = static_cast<state::editing::model::CameraKeyframeMode>(index);
        float const width =
            (index == 2) ? std::max(1.0f, availW - std::floor(btnW) * 2.0f - gap * 2.0f) : std::floor(btnW);
        std::string const label = lensModeChipLabel(value) + "##direct-lens-" + std::to_string(index);
        if (ImGui::Button(label.c_str(), {width, height})) {
            onClick(index);
        }
        std::string tip = keyframeModeName(value);
        if (hintText && *hintText != '\0') {
            tip += " · ";
            tip += hintText;
        }
        widgets::itemTooltip(tip.c_str());
    }

    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);
    ImGui::PopID();
}

} // namespace

bool DetailsPanel::drawClip(EditorFrameContext const& ctx) {
    auto const* selected = ctx.selection.getAs<state::editing::model::SelectedClip>();
    if (!selected) return false;

    auto const project = ctx.state.project;
    auto const hit     = state::editing::ClipOps::findClipWithCamera(*project, selected->clipId);
    if (!hit) {
        property::beginInspector(
            "playback.refactorEditor.details.clip"_tr(),
            "playback.refactorEditor.details.clipMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.clipMissing"_tr().c_str());
        return true;
    }
    auto const* camera   = hit.camera;
    auto const* clip     = hit.clip;
    bool const  editable = !camera->locked && !clip->locked;
    float const scale    = metrics::scale();

    std::string const subtitle = "playback.refactorEditor.inspector.writeTarget"_tr(camera->name) + " · "
                               + formatTick(clip->inTick) + " - " + formatTick(clip->outTick);
    std::string const lockBadge =
        (camera->locked || clip->locked) ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        ImGui::BeginDisabled(camera->locked);
        if (widgets::iconToggle(
                "##clip-export",
                clip->exportEnabled ? ICON_EYE : ICON_HIDE,
                "playback.refactorEditor.details.exportEnabled"_tr().c_str(),
                clip->exportEnabled,
                !camera->locked
            )) {
            EditorAction action{EditorActionType::SetClipExportEnabled};
            action.id    = clip->id;
            action.value = !clip->exportEnabled;
            ctx.submitAction(std::move(action));
        }
        ImGui::SameLine();
        if (widgets::iconToggle(
                "##clip-locked",
                ICON_LOCK,
                "playback.refactorEditor.details.locked"_tr().c_str(),
                clip->locked,
                !camera->locked
            )) {
            EditorAction action{EditorActionType::SetClipLocked};
            action.id    = clip->id;
            action.value = !clip->locked;
            ctx.submitAction(std::move(action));
        }
        ImGui::EndDisabled();
    };
    property::beginInspector("playback.refactorEditor.details.clip"_tr(), subtitle, headerOpts);

    int minIn  = 0;
    int maxOut = std::max(1, project->totalTicks);
    for (auto const& other : camera->clips) {
        if (other.id == clip->id) continue;
        if (other.outTick <= clip->inTick) minIn = std::max(minIn, other.outTick);
        if (other.inTick >= clip->outTick) maxOut = std::min(maxOut, other.inTick);
    }
    minIn  = std::clamp(minIn, 0, project->totalTicks);
    maxOut = std::clamp(maxOut, minIn, project->totalTicks);

    int const sourceTicks       = std::max(0, clip->outTick - clip->inTick);
    double    outputDurationSec = static_cast<double>(sourceTicks) / static_cast<double>(widgets::kTicksPerSecond);
    if (sourceTicks > 0 && keyframe::hasActiveSpeedCurve(*project)) {
        keyframe::SpeedTimeMapping const mapping(*project, clip->outTick);
        outputDurationSec = mapping.outputSecondsBetween(clip->inTick, clip->outTick);
    }

    int const  playhead  = ctx.state.currentTick;
    bool const canSetIn  = editable && minIn <= playhead && playhead < clip->outTick && playhead != clip->inTick;
    bool const canSetOut = editable && clip->inTick < playhead && playhead <= maxOut && playhead != clip->outTick;

    if (property::beginCard("##card-clip-timing", "playback.refactorEditor.details.cardTiming"_tr().c_str())) {
        float const clipLabelW = measureLabelColumn({
            "playback.refactorEditor.details.start"_tr(),
            "playback.refactorEditor.details.end"_tr(),
            "playback.refactorEditor.details.duration"_tr(),
            "playback.refactorEditor.details.outputDuration"_tr(),
        });

        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 3.0f * scale});
        if (ImGui::BeginTable(
                "##clip-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, clipLabelW);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            auto const drawClipTickRow = [&](char const* label,
                                             int         currentTickValue,
                                             auto&&      drawInputFn,
                                             char const* setBtnId,
                                             char const* setTip,
                                             bool        canSet,
                                             auto&&      onSetCurrentFn,
                                             char const* jumpBtnId,
                                             char const* jumpTip,
                                             auto&&      onJumpFn) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("%s", label);
                ImGui::TableNextColumn();

                std::string const hintText = formatTick(currentTickValue);
                float const       btnSize  = widgets::iconButtonSize();
                float const       btnGap   = 3.0f * scale;
                float const       hintW    = ImGui::CalcTextSize(hintText.c_str()).x;
                float const       availW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                float const       buttonsW = btnSize * 2.0f + btnGap * 2.0f;
                float const       inputW   = availW - buttonsW - hintW - btnGap;

                ImGui::BeginDisabled(!editable);
                if (inputW >= 48.0f * scale) {
                    ImGui::SetNextItemWidth(inputW);
                    drawInputFn();
                    ImGui::SameLine(0.0f, btnGap);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%s", hintText.c_str());
                    ImGui::SameLine(0.0f, btnGap);
                } else {
                    ImGui::SetNextItemWidth(std::max(48.0f * scale, availW - buttonsW));
                    drawInputFn();
                    ImGui::SameLine(0.0f, btnGap);
                }
                if (widgets::iconButton(setBtnId, ICON_CLOCK, setTip, canSet)) {
                    onSetCurrentFn();
                }
                ImGui::EndDisabled();
                // Keep jump-to-tick outside the disabled scope so locked clips remain inspectable.
                ImGui::SameLine(0.0f, btnGap);
                if (widgets::iconButton(jumpBtnId, ICON_EYE, jumpTip, true)) {
                    onJumpFn();
                }
            };

            int inTick = clip->inTick;
            drawClipTickRow(
                "playback.refactorEditor.details.start"_tr().c_str(),
                clip->inTick,
                [&] {
                    ImGui::InputInt("##clip-in", &inTick, 0, 0);
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        inTick = std::clamp(inTick, minIn, std::max(minIn, clip->outTick - 1));
                        if (inTick != clip->inTick) {
                            EditorAction action{EditorActionType::MoveAndTrimClip};
                            action.id            = clip->id;
                            action.tick          = inTick;
                            action.secondaryTick = clip->outTick;
                            ctx.submitAction(std::move(action));
                        }
                    }
                },
                "##clip-set-in",
                "playback.refactorEditor.inspector.clipSetStart"_tr().c_str(),
                canSetIn,
                [&] {
                    EditorAction action{EditorActionType::MoveAndTrimClip};
                    action.id            = clip->id;
                    action.tick          = playhead;
                    action.secondaryTick = clip->outTick;
                    ctx.submitAction(std::move(action));
                },
                "##clip-jump-in",
                "playback.refactorEditor.inspector.clipJumpStart"_tr().c_str(),
                [&] { ctx.dispatch(state::editor::actions::SeekTo{clip->inTick}); }
            );

            int outTick = clip->outTick;
            drawClipTickRow(
                "playback.refactorEditor.details.end"_tr().c_str(),
                clip->outTick,
                [&] {
                    ImGui::InputInt("##clip-out", &outTick, 0, 0);
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        outTick = std::clamp(outTick, std::min(maxOut, clip->inTick + 1), maxOut);
                        if (outTick != clip->outTick) {
                            EditorAction action{EditorActionType::MoveAndTrimClip};
                            action.id            = clip->id;
                            action.tick          = clip->inTick;
                            action.secondaryTick = outTick;
                            ctx.submitAction(std::move(action));
                        }
                    }
                },
                "##clip-set-out",
                "playback.refactorEditor.inspector.clipSetEnd"_tr().c_str(),
                canSetOut,
                [&] {
                    EditorAction action{EditorActionType::MoveAndTrimClip};
                    action.id            = clip->id;
                    action.tick          = clip->inTick;
                    action.secondaryTick = playhead;
                    ctx.submitAction(std::move(action));
                },
                "##clip-jump-out",
                "playback.refactorEditor.inspector.clipJumpEnd"_tr().c_str(),
                [&] { ctx.dispatch(state::editor::actions::SeekTo{clip->outTick}); }
            );

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.duration"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(formatTick(sourceTicks).c_str());

            char outDurBuf[32]{};
            std::snprintf(outDurBuf, sizeof(outDurBuf), "%.2f s", outputDurationSec);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.outputDuration"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(outDurBuf);

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        property::endCard();
    }

    if (property::beginCard("##card-clip-actions", "playback.refactorEditor.details.cardActions"_tr().c_str())) {
        bool const canSplit = editable && clip->inTick < playhead && playhead < clip->outTick;
        if (property::actionButton(
                "playback.refactorEditor.details.splitClipAtPlayhead"_tr().c_str(),
                canSplit,
                property::ButtonVariant::Secondary,
                ICON_SPLIT
            )) {
            EditorAction action{EditorActionType::SplitClip};
            action.id   = clip->id;
            action.tick = playhead;
            ctx.submitAction(std::move(action));
        }
        bool const canTrimIn  = editable && minIn <= playhead && playhead < clip->outTick && playhead != clip->inTick;
        bool const canTrimOut = editable && clip->inTick < playhead && playhead <= maxOut && playhead != clip->outTick;
        std::string const trimInLabel  = "playback.refactorEditor.details.trimClipInToPlayhead"_tr();
        std::string const trimOutLabel = "playback.refactorEditor.details.trimClipOutToPlayhead"_tr();
        int const         trimChoice   = property::actionButtonPair(
            {trimInLabel.c_str(), ICON_CHEVRONS_RIGHT, property::ButtonVariant::Secondary, canTrimIn},
            {trimOutLabel.c_str(), ICON_CHEVRONS_LEFT, property::ButtonVariant::Secondary, canTrimOut}
        );
        if (trimChoice == 0) {
            EditorAction action{EditorActionType::MoveAndTrimClip};
            action.id            = clip->id;
            action.tick          = playhead;
            action.secondaryTick = clip->outTick;
            ctx.submitAction(std::move(action));
        } else if (trimChoice == 1) {
            EditorAction action{EditorActionType::MoveAndTrimClip};
            action.id            = clip->id;
            action.tick          = clip->inTick;
            action.secondaryTick = playhead;
            ctx.submitAction(std::move(action));
        }
        property::separator();
        bool const canExport = ctx.state.capabilities.videoExport
                            && !exporting::isExportActive(ctx.state.exportStatus.state) && project->totalTicks > 0;
        if (property::actionButton(
                "playback.refactorEditor.details.exportClip"_tr().c_str(),
                canExport,
                property::ButtonVariant::Primary,
                ICON_EXPORT
            )) {
            ctx.dispatch(state::editor::actions::OpenExportSingleClip{clip->id});
        }
        property::endCard();
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.details.deleteClip"_tr().c_str(),
            editable,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::DeleteClip};
        action.id = clip->id;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    if (camera->locked) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.cameraLocked"_tr().c_str());
        ImGui::PopTextWrapPos();
    } else if (clip->locked) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.clipLocked"_tr().c_str());
        ImGui::PopTextWrapPos();
    }
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawClipCuts(EditorFrameContext const& ctx) {
    auto const& selection = ctx.selection;
    if (selection.clipCutCount() == 0) return false;

    size_t seamCount = 0;
    size_t gapCount  = 0;
    for (auto const& cut : selection.clipCuts()) {
        if (cut.isSeam()) ++seamCount;
        else if (cut.isGap()) ++gapCount;
    }

    std::string const title = selection.clipCutCount() == 1
                                ? "playback.refactorEditor.details.clipCut"_tr()
                                : "playback.refactorEditor.details.clipCutsSelected"_tr(selection.clipCutCount());
    std::string       subtitle;
    if (seamCount > 0 && gapCount > 0) {
        subtitle = "playback.refactorEditor.details.clipCutSeamCount"_tr() + " · "
                 + "playback.refactorEditor.details.clipCutGapCount"_tr();
    } else if (seamCount > 0) {
        subtitle = "playback.refactorEditor.details.clipCutSeamCount"_tr();
    } else if (gapCount > 0) {
        subtitle = "playback.refactorEditor.details.clipCutGapCount"_tr();
    }
    std::string const                badge = std::to_string(selection.clipCutCount());
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText  = badge;
    headerOpts.badgeColor = theme::kWarning;
    property::beginInspector(title, subtitle, headerOpts);

    if (property::beginCard("##card-clip-cuts", "playback.refactorEditor.details.clipCutsSection"_tr().c_str())) {
        property::textRow(
            "playback.refactorEditor.details.clipCutCount"_tr().c_str(),
            std::to_string(selection.clipCutCount()).c_str()
        );
        if (seamCount > 0) {
            property::textRow(
                "playback.refactorEditor.details.clipCutSeamCount"_tr().c_str(),
                std::to_string(seamCount).c_str()
            );
        }
        if (gapCount > 0) {
            property::textRow(
                "playback.refactorEditor.details.clipCutGapCount"_tr().c_str(),
                std::to_string(gapCount).c_str()
            );
        }
        property::separator();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.clipCutsHint"_tr().c_str());
        ImGui::PopTextWrapPos();
        property::endCard();
    }

    property::beginDangerFooter();
    auto const project     = ctx.state.project;
    bool const canHealCuts = project && hasHealableClipCuts(*project, selection.clipCuts(), project->totalTicks);
    if (property::actionButton(
            "playback.refactorEditor.details.restoreSelectedCuts"_tr().c_str(),
            canHealCuts,
            property::ButtonVariant::Warning,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::HealClipCuts};
        action.clipCuts = selection.clipCuts();
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawCamera(EditorFrameContext const& ctx) {
    auto const  project   = ctx.state.project;
    auto const& selection = ctx.selection;
    auto const  submit    = [&ctx](EditorAction action) { ctx.submitAction(std::move(action)); };

    auto const* selectedCamera = selection.getAs<state::editing::model::SelectedCamera>();
    if (!selectedCamera) return false;

    auto const* camera = findById(project->cameras, selectedCamera->cameraId);
    if (!camera) {
        property::beginInspector(
            "playback.refactorEditor.details.camera"_tr(),
            "playback.refactorEditor.details.cameraMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.cameraMissing"_tr().c_str());
        return true;
    }

    size_t enabledClips = 0;
    for (auto const& clip : camera->clips) {
        if (clip.exportEnabled) ++enabledClips;
    }
    std::string const subtitle = "playback.refactorEditor.details.cameraTrackSubtitle"_tr(
        camera->keysByTick.size(),
        enabledClips,
        camera->clips.size()
    );
    std::string const lockBadge = camera->locked ? "playback.refactorEditor.details.locked"_tr() : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText       = lockBadge;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(2);
    headerOpts.renderRightSlot = [&] {
        if (widgets::iconToggle(
                "##cam-enabled",
                camera->enabled ? ICON_EYE : ICON_HIDE,
                "playback.refactorEditor.details.enabled"_tr().c_str(),
                camera->enabled
            )) {
            EditorAction action{EditorActionType::SetCameraEnabled};
            action.id    = camera->id;
            action.value = !camera->enabled;
            submit(std::move(action));
        }
        ImGui::SameLine();
        if (widgets::iconToggle(
                "##cam-locked",
                ICON_LOCK,
                "playback.refactorEditor.details.locked"_tr().c_str(),
                camera->locked
            )) {
            EditorAction action{EditorActionType::SetCameraLocked};
            action.id    = camera->id;
            action.value = !camera->locked;
            submit(std::move(action));
        }
    };
    property::beginInspector(camera->name, subtitle, headerOpts);

    if (property::beginCard(
            "##card-cam-playhead",
            "playback.refactorEditor.details.cardPlayheadKeyframe"_tr().c_str()
        )) {
        ImGui::BeginDisabled(camera->locked);
        int const   playheadTick     = std::clamp(ctx.state.currentTick, 0, project->totalTicks);
        auto const  exactIt          = camera->keysByTick.find(playheadTick);
        bool const  hasKeyAtPlayhead = exactIt != camera->keysByTick.end();
        std::string activeLensText;
        if (camera->keysByTick.empty()) {
            activeLensText = "playback.refactorEditor.details.noKeyframesYet"_tr();
        } else {
            auto const upper = camera->keysByTick.upper_bound(playheadTick);
            if (upper == camera->keysByTick.begin()) {
                activeLensText = "playback.refactorEditor.details.beforeFirstKeyframe"_tr();
            } else {
                auto const& activeKey = std::prev(upper)->second;
                activeLensText        = keyframeModeName(activeKey.mode);
                if (activeKey.mode != state::editing::model::CameraKeyframeMode::Interpolated) {
                    activeLensText +=
                        " · "
                        + playerSubjectLabel(
                            ctx.state.replayPlayers,
                            ctx.state.replayEntities,
                            activeKey.subject,
                            activeKey.subject == ctx.state.replaySubjectChoice ? ctx.state.replaySubjectLabel
                                                                               : std::string_view{}
                        );
                }
            }
        }

        if (hasKeyAtPlayhead) {
            std::string const modeLabel = keyframeShortModeLabel(exactIt->second);
            property::statusPill(
                "playback.refactorEditor.details.playheadHasKey"_tr(formatTick(playheadTick), modeLabel).c_str(),
                theme::kWarning
            );
        } else {
            property::statusPill(
                "playback.refactorEditor.details.playheadEmpty"_tr(formatTick(playheadTick)).c_str(),
                theme::kAccent
            );
        }
        property::textRow("playback.refactorEditor.details.activeLensAtPlayhead"_tr().c_str(), activeLensText.c_str());
        property::separator();

        if (property::actionButton(
                (hasKeyAtPlayhead ? "playback.refactorEditor.details.overwriteMatchPreviewAtPlayhead"_tr()
                                  : "playback.refactorEditor.details.addMatchPreviewAtPlayhead"_tr())
                    .c_str(),
                true,
                hasKeyAtPlayhead ? property::ButtonVariant::Warning : property::ButtonVariant::Primary,
                ICON_ADD_KEYFRAME
            )) {
            EditorAction action{EditorActionType::AddCameraKeyframe};
            action.id   = camera->id;
            action.tick = playheadTick;
            submit(std::move(action));
            ctx.dispatch(state::editor::actions::FocusCameraKeyframe{camera->id, playheadTick});
        }

        std::string const directLabel = hasKeyAtPlayhead
                                          ? "playback.refactorEditor.details.directOverwriteLensLabel"_tr()
                                          : "playback.refactorEditor.details.directInsertLensLabel"_tr();
        std::string const hintText    = hasKeyAtPlayhead ? "playback.refactorEditor.details.instantOverwriteHint"_tr()
                                                         : "playback.refactorEditor.details.instantWriteHint"_tr();
        ImGui::TextDisabled("%s", directLabel.c_str());
        float const hintW = ImGui::CalcTextSize(hintText.c_str()).x;
        if (ImGui::GetContentRegionAvail().x > ImGui::GetItemRectSize().x + hintW + 8.0f * metrics::scale()) {
            ImGui::SameLine(0.0f, std::max(6.0f * metrics::scale(), ImGui::GetContentRegionAvail().x - hintW));
            ImGui::TextDisabled("%s", hintText.c_str());
        }
        drawDirectLensButtons("camera-direct-lens", hintText.c_str(), [&](int modeIndex) {
            EditorAction action{EditorActionType::AddCameraKeyframe};
            action.id    = camera->id;
            action.tick  = playheadTick;
            action.value = true;
            action.kind  = modeIndex;
            submit(std::move(action));
            ctx.dispatch(state::editor::actions::FocusCameraKeyframe{camera->id, playheadTick});
        });
        ImGui::EndDisabled();
        property::endCard();
    }

    bool                  hasShake     = camera->shake.has_value();
    bool                  shakeToggled = false;
    property::CardOptions shakeOpts{};
    shakeOpts.defaultOpen    = hasShake;
    shakeOpts.collapsible    = true;
    shakeOpts.toggleValue    = &hasShake;
    shakeOpts.toggleChanged  = &shakeToggled;
    shakeOpts.toggleDisabled = camera->locked;
    bool const shakeOpen =
        property::beginCard("##card-cam-shake", "playback.refactorEditor.details.cameraShake"_tr().c_str(), shakeOpts);
    if (shakeToggled) {
        EditorAction action{EditorActionType::SetCameraShake};
        action.id = camera->id;
        if (hasShake) {
            if (auto const draftIt = mCameraShakeDrafts.find(camera->id); draftIt != mCameraShakeDrafts.end()) {
                auto restored      = draftIt->second;
                restored.startTick = std::clamp(restored.startTick, 0, project->totalTicks);
                restored.endTick   = std::clamp(restored.endTick, restored.startTick, project->totalTicks);
                action.shake       = restored;
            } else {
                int startTick = std::clamp(ctx.state.currentTick, 0, project->totalTicks);
                int endTick   = std::clamp(startTick + 40, startTick, project->totalTicks);
                if (camera->keysByTick.size() >= 2) {
                    startTick = camera->keysByTick.begin()->first;
                    endTick   = camera->keysByTick.rbegin()->first;
                }
                action.shake = state::editing::model::CameraShake{
                    startTick,
                    endTick,
                    0.0f,
                    1.0f,
                    1.0f,
                };
            }
        } else if (camera->shake) {
            mCameraShakeDrafts[camera->id] = *camera->shake;
        }
        submit(std::move(action));
    }
    if (shakeOpen) {
        auto const fallbackShake = [&]() {
            if (auto const draftIt = mCameraShakeDrafts.find(camera->id); draftIt != mCameraShakeDrafts.end()) {
                return draftIt->second;
            }
            return state::editing::model::CameraShake{0, std::min(40, project->totalTicks), 0.0f, 1.0f, 1.0f};
        };
        auto        shake      = camera->shake ? *camera->shake : fallbackShake();
        bool        edited     = false;
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.details.start"_tr(),
            "playback.refactorEditor.details.end"_tr(),
            "playback.refactorEditor.details.shakePositionAmplitude"_tr(),
            "playback.refactorEditor.details.shakeRotationAmplitude"_tr(),
            "playback.refactorEditor.details.shakeFrequency"_tr(),
        });
        ImGui::BeginDisabled(camera->locked || !camera->shake.has_value());
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##camera-shake-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.start"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputInt("##shake-start", &shake.startTick, 0, 0);
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                shake.startTick = std::clamp(shake.startTick, 0, project->totalTicks);
                shake.endTick   = std::max(shake.endTick, shake.startTick);
                edited          = true;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.end"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputInt("##shake-end", &shake.endTick, 0, 0);
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                shake.endTick = std::clamp(shake.endTick, shake.startTick, project->totalTicks);
                edited        = true;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.shakePositionAmplitude"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputFloat("##shake-pos", &shake.positionAmplitude, 0.0f, 0.0f, "%.2f");
            if (ImGui::IsItemDeactivatedAfterEdit() && std::isfinite(shake.positionAmplitude)) {
                shake.positionAmplitude = std::max(0.0f, shake.positionAmplitude);
                edited                  = true;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.shakeRotationAmplitude"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputFloat("##shake-rot", &shake.rotationAmplitude, 0.0f, 0.0f, "%.2f°");
            if (ImGui::IsItemDeactivatedAfterEdit() && std::isfinite(shake.rotationAmplitude)) {
                shake.rotationAmplitude = std::max(0.0f, shake.rotationAmplitude);
                edited                  = true;
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.shakeFrequency"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputFloat("##shake-freq", &shake.frequency, 0.0f, 0.0f, "%.2f");
            if (ImGui::IsItemDeactivatedAfterEdit() && std::isfinite(shake.frequency)) {
                shake.frequency = std::clamp(shake.frequency, 0.01f, 100.0f);
                edited          = true;
            }

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        ImGui::EndDisabled();
        if (edited && camera->shake) {
            mCameraShakeDrafts[camera->id] = shake;
            EditorAction action{EditorActionType::SetCameraShake};
            action.id    = camera->id;
            action.shake = shake;
            submit(std::move(action));
        }
        property::endCard();
    }

    property::beginDangerFooter();
    bool const canResetClips = !camera->locked && project->totalTicks > 0
                            && std::ranges::none_of(camera->clips, &state::editing::model::Clip::locked)
                            && !isCameraFullRangeDefault(*camera, project->totalTicks);
    if (property::actionButton(
            "playback.refactorEditor.details.resetTrackClipsToFull"_tr().c_str(),
            canResetClips,
            property::ButtonVariant::Warning,
            ICON_RESET
        )) {
        EditorAction action{EditorActionType::ResetClipsToFullRange};
        action.id = camera->id;
        submit(std::move(action));
    }
    if (property::actionButton(
            "playback.refactorEditor.details.deleteCamera"_tr().c_str(),
            !camera->locked && project->cameras.size() > 1,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::DeleteCamera};
        action.id = camera->id;
        submit(std::move(action));
    }
    if (camera->locked) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.cameraLocked"_tr().c_str());
        ImGui::PopTextWrapPos();
    }
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawKeyframes(EditorFrameContext const& ctx) {
    auto const& selection = ctx.selection;
    if (selection.keyframeCount() <= 1) return false;
    auto const project = ctx.state.project;

    std::vector<state::editing::model::KeyframeRef> refs;
    std::optional<int>                              shared;
    bool                                            mixed = false;
    std::optional<int>                              sharedMode;
    bool                                            mixedMode            = false;
    bool                                            anyInterpolated      = false;
    bool                                            anyPerson            = false;
    bool                                            anyThirdPerson       = false;
    bool                                            anyCustomThirdPerson = false;
    std::optional<bool>                             sharedThirdPersonCustom;
    bool                                            mixedThirdPersonCustom = false;
    bool                                            anyLookAtEnabled       = false;
    std::optional<bool>                             sharedLookAtEnabled;
    bool                                            mixedLookAtEnabled = false;
    std::optional<std::string>                      sharedLookAtTarget;
    bool                                            mixedLookAtTarget = false;
    std::optional<std::string>                      sharedSubject;
    bool                                            mixedSubject = false;
    std::optional<bool>                             sharedIgnore;
    bool                                            mixedIgnore      = false;
    int                                             tracks           = 0;
    size_t                                          freeCount        = 0;
    size_t                                          firstPersonCount = 0;
    size_t                                          thirdPersonCount = 0;
    size_t                                          evaluatorCount   = 0;
    bool                                            anyUnlocked      = false;
    std::string                                     lastTrack;
    for (auto const& entry : selection.keyframes()) {
        refs.push_back({entry.trackId, entry.tick, std::nullopt});
        if (entry.trackId != lastTrack) {
            ++tracks;
            lastTrack = entry.trackId;
        }
        auto const* camera = findById(project->cameras, entry.trackId);
        if (!camera) continue;
        auto const key = camera->keysByTick.find(entry.tick);
        if (key == camera->keysByTick.end()) continue;
        if (!camera->locked) anyUnlocked = true;
        int const mode = static_cast<int>(key->second.mode);
        if (!sharedMode) sharedMode = mode;
        else if (*sharedMode != mode) mixedMode = true;
        bool isEvaluator = false;
        if (key->second.mode == state::editing::model::CameraKeyframeMode::Interpolated) {
            ++freeCount;
            anyInterpolated = true;
            isEvaluator     = true;
            if (!sharedLookAtEnabled) sharedLookAtEnabled = key->second.lookAtEnabled;
            else if (*sharedLookAtEnabled != key->second.lookAtEnabled) mixedLookAtEnabled = true;
            if (key->second.lookAtEnabled) {
                anyLookAtEnabled = true;
                if (!sharedLookAtTarget) sharedLookAtTarget = key->second.lookAtTarget;
                else if (*sharedLookAtTarget != key->second.lookAtTarget) mixedLookAtTarget = true;
            }
        } else {
            if (key->second.mode == state::editing::model::CameraKeyframeMode::FirstPerson) ++firstPersonCount;
            else ++thirdPersonCount;
            anyPerson = true;
            if (!sharedSubject) sharedSubject = key->second.subject;
            else if (*sharedSubject != key->second.subject) mixedSubject = true;
            if (key->second.mode == state::editing::model::CameraKeyframeMode::ThirdPerson) {
                anyThirdPerson = true;
                if (!sharedThirdPersonCustom) sharedThirdPersonCustom = key->second.thirdPersonCustom;
                else if (*sharedThirdPersonCustom != key->second.thirdPersonCustom) mixedThirdPersonCustom = true;
                if (key->second.thirdPersonCustom) {
                    anyCustomThirdPerson = true;
                    isEvaluator          = true;
                }
            }
        }
        if (isEvaluator) {
            ++evaluatorCount;
            int const type = static_cast<int>(key->second.interpolationType);
            if (!shared) shared = type;
            else if (*shared != type) mixed = true;
            if (!sharedIgnore) sharedIgnore = key->second.ignoreClipSpeed;
            else if (*sharedIgnore != key->second.ignoreClipSpeed) mixedIgnore = true;
        }
    }

    size_t const      cutCount = selection.clipCutCount();
    std::string const title =
        cutCount > 0 ? "playback.refactorEditor.details.mixedBoxSelected"_tr(selection.keyframeCount(), cutCount)
                     : "playback.refactorEditor.details.keyframesSelected"_tr(selection.keyframeCount());
    std::string const subtitle = "playback.refactorEditor.details.trackCount"_tr(tracks);
    std::string const cutBadge =
        cutCount > 0 ? "playback.refactorEditor.details.clipCutsSelected"_tr(cutCount) : std::string{};
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText  = cutBadge;
    headerOpts.badgeColor = theme::kWarning;
    property::beginInspector(title, subtitle, headerOpts);

    if (mixedMode) {
        std::vector<std::pair<std::string, ImU32>> distPills;
        if (freeCount > 0) {
            distPills.emplace_back(
                lensModeChipLabel(state::editing::model::CameraKeyframeMode::Interpolated) + " "
                    + std::to_string(freeCount),
                theme::kKeyframe
            );
        }
        if (firstPersonCount > 0) {
            distPills.emplace_back(
                lensModeChipLabel(state::editing::model::CameraKeyframeMode::FirstPerson) + " "
                    + std::to_string(firstPersonCount),
                theme::kKeyframeFirstPerson
            );
        }
        if (thirdPersonCount > 0) {
            distPills.emplace_back(
                lensModeChipLabel(state::editing::model::CameraKeyframeMode::ThirdPerson) + " "
                    + std::to_string(thirdPersonCount),
                theme::kKeyframeThirdPerson
            );
        }
        drawInlineStatusPills(distPills);
    }

    std::string const     scopeAll = "playback.refactorEditor.details.scopeAll"_tr(selection.keyframeCount());
    property::CardOptions lensCardOpts{};
    lensCardOpts.badgeText = scopeAll.c_str();
    if (property::beginCard(
            "##card-batch-lens",
            "playback.refactorEditor.details.cardBatchLens"_tr().c_str(),
            lensCardOpts
        )) {
        if (mixedMode) {
            property::statusPill("playback.refactorEditor.details.mixedClickToConvert"_tr().c_str(), theme::kWarning);
        }
        drawLensModeChips("batch-lens-mode", sharedMode, mixedMode, [&](int modeIndex) {
            EditorAction action{EditorActionType::SetKeyframesMode};
            action.keyframeRefs = refs;
            action.kind         = modeIndex;
            ctx.submitAction(std::move(action));
        });
        if (anyPerson) {
            property::separator();
            property::statusPill(
                "playback.refactorEditor.details.scopePersonOnly"_tr(firstPersonCount + thirdPersonCount).c_str(),
                theme::kKeyframeFirstPerson
            );
            drawCompactSubjectPicker(
                "keyframes-subject",
                ctx,
                "playback.refactorEditor.details.keyframeSubject"_tr().c_str(),
                sharedSubject.value_or(std::string{}),
                mixedSubject || !sharedSubject,
                [&](std::string pickedUuid) {
                    EditorAction action{EditorActionType::SetKeyframesSubject};
                    action.keyframeRefs = refs;
                    action.secondaryId  = std::move(pickedUuid);
                    ctx.submitAction(std::move(action));
                }
            );
        }
        property::endCard();
    }

    std::string const partialHint = "playback.refactorEditor.details.partialEnabled"_tr();
    if (anyInterpolated || anyCustomThirdPerson) {
        std::string const scopeRatio =
            "playback.refactorEditor.details.scopeRatio"_tr(evaluatorCount, selection.keyframeCount());
        property::CardOptions curveCardOpts{};
        curveCardOpts.badgeText = scopeRatio.c_str();
        if (property::beginCard(
                "##card-batch-curve",
                "playback.refactorEditor.details.cardBatchCurve"_tr().c_str(),
                curveCardOpts
            )) {
            float const scale      = metrics::scale();
            float const labelWidth = measureLabelColumn({
                "playback.refactorEditor.details.interpolation"_tr(),
            });
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
            if (ImGui::BeginTable(
                    "##batch-keyframe-properties",
                    2,
                    ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
                )) {
                ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
                ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("%s", "playback.refactorEditor.details.interpolation"_tr().c_str());
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-1.0f);
                std::string const preview =
                    mixed || !shared
                        ? "playback.refactorEditor.details.mixed"_tr()
                        : interpolationName(static_cast<state::editing::model::CameraInterpolationType>(*shared));
                if (widgets::beginCombo("##batch-interpolation", preview.c_str())) {
                    for (int index = 0; index < 8; ++index) {
                        auto const value = static_cast<state::editing::model::CameraInterpolationType>(index);
                        if (ImGui::Selectable(interpolationName(value).c_str(), !mixed && shared == index)) {
                            EditorAction action{EditorActionType::SetKeyframesInterpolation};
                            action.keyframeRefs = refs;
                            action.kind         = index;
                            ctx.submitAction(std::move(action));
                        }
                    }
                    widgets::endCombo();
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();

            property::separator();
            property::TriState const ignoreState =
                mixedIgnore ? property::TriState::Mixed
                            : (sharedIgnore.value_or(false) ? property::TriState::On : property::TriState::Off);
            if (property::triStateCheckbox(
                    ("playback.refactorEditor.details.ignoreClipSpeed"_tr() + "##batch-ignore-clip-speed").c_str(),
                    ignoreState,
                    mixedIgnore ? partialHint.c_str() : nullptr
                )) {
                EditorAction action{EditorActionType::SetKeyframesIgnoreClipSpeed};
                action.keyframeRefs = refs;
                action.value        = (ignoreState != property::TriState::On);
                ctx.submitAction(std::move(action));
            }
            widgets::itemTooltip("playback.refactorEditor.details.ignoreClipSpeedHint"_tr().c_str());
            property::endCard();
        }
    }

    if (anyInterpolated) {
        std::string const     scopeFree = "playback.refactorEditor.details.scopeFreeOnly"_tr(freeCount);
        property::CardOptions lookAtCardOpts{};
        lookAtCardOpts.badgeText = scopeFree.c_str();
        if (property::beginCard(
                "##card-batch-lookat",
                "playback.refactorEditor.details.cardLookAt"_tr().c_str(),
                lookAtCardOpts
            )) {
            property::TriState const lookAtState =
                mixedLookAtEnabled
                    ? property::TriState::Mixed
                    : (sharedLookAtEnabled.value_or(false) ? property::TriState::On : property::TriState::Off);
            if (property::triStateCheckbox(
                    ("playback.refactorEditor.details.lookAtEntity"_tr() + "##batch-lookat-enabled").c_str(),
                    lookAtState,
                    mixedLookAtEnabled ? partialHint.c_str() : nullptr
                )) {
                EditorAction action{EditorActionType::SetKeyframesLookAt};
                action.keyframeRefs  = refs;
                action.value         = (lookAtState != property::TriState::On);
                action.secondaryId   = sharedLookAtTarget.value_or(std::string{});
                action.secondaryTick = 1;
                ctx.submitAction(std::move(action));
            }
            if (anyLookAtEnabled) {
                bool const targetMixed = mixedLookAtEnabled || mixedLookAtTarget || !sharedLookAtTarget;
                drawCompactSubjectPicker(
                    "keyframes-lookat",
                    ctx,
                    "playback.refactorEditor.details.lookAtTarget"_tr().c_str(),
                    sharedLookAtTarget.value_or(std::string{}),
                    targetMixed,
                    [&](std::string pickedUuid) {
                        EditorAction action{EditorActionType::SetKeyframesLookAt};
                        action.keyframeRefs  = refs;
                        action.value         = true;
                        action.secondaryId   = std::move(pickedUuid);
                        action.secondaryTick = 1;
                        ctx.submitAction(std::move(action));
                    }
                );
            }
            property::endCard();
        }
    }

    if (anyThirdPerson) {
        std::string const     scope3P = "playback.refactorEditor.details.scopeThirdPersonOnly"_tr(thirdPersonCount);
        property::CardOptions thirdPersonCardOpts{};
        thirdPersonCardOpts.badgeText = scope3P.c_str();
        if (property::beginCard(
                "##card-batch-3p",
                "playback.refactorEditor.details.cardBatchThirdPerson"_tr().c_str(),
                thirdPersonCardOpts
            )) {
            drawThirdPersonStyleChips(
                "batch-3p-style",
                sharedThirdPersonCustom,
                mixedThirdPersonCustom,
                [&](bool custom) {
                    if (!mixedThirdPersonCustom && sharedThirdPersonCustom && *sharedThirdPersonCustom == custom)
                        return;
                    EditorAction action{EditorActionType::SetKeyframesThirdPersonCustom};
                    action.keyframeRefs = refs;
                    action.value        = custom;
                    ctx.submitAction(std::move(action));
                }
            );
            property::endCard();
        }
    }

    property::beginDangerFooter();
    if (cutCount > 0) {
        drawMixedCutsFooter(ctx, refs, selection.keyframeCount(), anyUnlocked);
    } else {
        if (property::actionButton(
                "playback.refactorEditor.details.deleteKeyframes"_tr(selection.keyframeCount()).c_str(),
                anyUnlocked,
                property::ButtonVariant::Danger,
                ICON_TRASH
            )) {
            EditorAction action{EditorActionType::DeleteCameraKeyframes};
            action.keyframeRefs = std::move(refs);
            ctx.submitAction(std::move(action));
            ctx.selection.clear();
        }
        drawWrappedHint("playback.refactorEditor.details.multiKeyframeHint"_tr());
    }
    property::endDangerFooter();
    return true;
}

void DetailsPanel::drawKeyframeInterpolationRows(
    EditorFrameContext const&                    ctx,
    state::editing::model::CameraEntity const&   camera,
    int                                          originalTick,
    state::editing::model::CameraKeyframe const& keyframe
) {
    auto const submit        = [&ctx](EditorAction action) { ctx.submitAction(std::move(action)); };
    int const  interpolation = static_cast<int>(keyframe.interpolationType);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", "playback.refactorEditor.details.interpolation"_tr().c_str());
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-1.0f);
    if (widgets::beginCombo("##interpolation", interpolationName(keyframe.interpolationType).c_str())) {
        for (int index = 0; index < 8; ++index) {
            auto const value = static_cast<state::editing::model::CameraInterpolationType>(index);
            if (ImGui::Selectable(interpolationName(value).c_str(), index == interpolation)) {
                EditorAction action{EditorActionType::SetKeyframeInterpolation};
                action.id   = camera.id;
                action.tick = originalTick;
                action.kind = index;
                submit(std::move(action));
            }
        }
        widgets::endCombo();
    }

    if (keyframe.interpolationType == state::editing::model::CameraInterpolationType::CubicBezier) {
        if (mBezierDragHandle != 0 && (mBezierDragCameraId != camera.id || mBezierDragTick != originalTick)) {
            mBezierDragHandle = 0;
        }
        int const prevHandle = mBezierDragHandle;
        drawBezierCurveRows(
            "bezier",
            camera.locked,
            keyframe.bezierCtrl1,
            keyframe.bezierCtrl2,
            mBezierDragHandle,
            mBezierDraftCtrl1,
            mBezierDraftCtrl2,
            [&](state::editing::model::Vec2 c1, state::editing::model::Vec2 c2) {
                EditorAction action{EditorActionType::SetKeyframeBezierControls};
                action.id          = camera.id;
                action.tick        = originalTick;
                action.bezierCtrl1 = c1;
                action.bezierCtrl2 = c2;
                submit(std::move(action));
            }
        );
        if (prevHandle == 0 && mBezierDragHandle != 0) {
            mBezierDragCameraId = camera.id;
            mBezierDragTick     = originalTick;
        }
    }
}

bool DetailsPanel::drawKeyframe(EditorFrameContext const& ctx) {
    auto const  project            = ctx.state.project;
    auto const& selection          = ctx.selection;
    auto const  submit             = [&ctx](EditorAction action) { ctx.submitAction(std::move(action)); };
    auto const  clearKeyframeDrags = [&] {
        mBezierDragHandle = 0;
        mBezierDragCameraId.clear();
        mBezierDragTick       = -1;
        mLookAtOffsetDragging = false;
        mLookAtOffsetDragCameraId.clear();
        mLookAtOffsetDragTick = -1;
        clearTransformDrafts();
    };

    auto const* selected = selection.getAs<state::editing::model::SelectedKeyframe>();
    if (!selected) {
        clearKeyframeDrags();
        return false;
    }

    auto const* camera = findById(project->cameras, selected->trackId);
    if (!camera) {
        clearKeyframeDrags();
        property::beginInspector(
            "playback.refactorEditor.details.cameraKeyframe"_tr(),
            "playback.refactorEditor.details.cameraMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }
    auto const key = camera->keysByTick.find(selected->tick);
    if (key == camera->keysByTick.end()) {
        clearKeyframeDrags();
        property::beginInspector("playback.refactorEditor.details.cameraKeyframe"_tr(), camera->name);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.keyframeMissing"_tr().c_str());
        return true;
    }
    if (mLookAtOffsetDragging
        && (camera->locked || key->second.mode != state::editing::model::CameraKeyframeMode::Interpolated
            || !key->second.lookAtEnabled || mLookAtOffsetDragCameraId != camera->id
            || mLookAtOffsetDragTick != key->first)) {
        mLookAtOffsetDragging = false;
        mLookAtOffsetDragCameraId.clear();
        mLookAtOffsetDragTick = -1;
    }

    int const    originalTick  = key->first;
    bool const   isFree        = key->second.mode == state::editing::model::CameraKeyframeMode::Interpolated;
    bool const   isFirstPerson = key->second.mode == state::editing::model::CameraKeyframeMode::FirstPerson;
    bool const   isThirdPerson = key->second.mode == state::editing::model::CameraKeyframeMode::ThirdPerson;
    bool const   isCustomThird = isThirdPerson && key->second.thirdPersonCustom;
    bool const   isPerson      = !isFree;
    size_t const cutCount      = selection.clipCutCount();

    ImU32 const modeAccent =
        isFree ? theme::kKeyframe : (isFirstPerson ? theme::kKeyframeFirstPerson : theme::kKeyframeThirdPerson);
    std::string const badgeText = keyframeShortModeLabel(key->second) + " · " + formatTick(originalTick) + " (#"
                                + std::to_string(originalTick) + ")";
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText       = badgeText;
    headerOpts.badgeColor      = modeAccent;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] {
        if (widgets::iconButton(
                "##seek-keyframe",
                ICON_CLOCK,
                "playback.refactorEditor.details.seekToKeyframeTip"_tr().c_str(),
                ctx.state.currentTick != originalTick
            )) {
            ctx.dispatch(state::editor::actions::SeekTo{originalTick});
        }
    };
    property::beginInspector(
        "playback.refactorEditor.details.cameraKeyframe"_tr(),
        "playback.refactorEditor.inspector.writeTarget"_tr(camera->name),
        headerOpts
    );

    if (cutCount > 0) {
        property::statusPill("playback.refactorEditor.details.clipCutsSelected"_tr(cutCount).c_str(), theme::kWarning);
    }

    if (ctx.state.replayVisible && (isFree || isCustomThird)) {
        std::string const jumpLabel    = "playback.refactorEditor.details.jumpToKeyframe"_tr();
        std::string const jumpTip      = "playback.refactorEditor.details.jumpToKeyframeTip"_tr();
        std::string const captureLabel = "playback.refactorEditor.details.captureFromView"_tr();
        std::string const captureTip   = "playback.refactorEditor.details.captureFromViewTip"_tr();
        int const         viewChoice   = property::actionButtonPair(
            {jumpLabel.c_str(), ICON_EYE, property::ButtonVariant::Secondary, true, jumpTip.c_str()},
            {captureLabel.c_str(), ICON_CAMERA, property::ButtonVariant::Warning, !camera->locked, captureTip.c_str()}
        );
        if (viewChoice == 0) {
            EditorAction action{EditorActionType::MoveViewToKeyframe};
            action.id   = camera->id;
            action.tick = originalTick;
            submit(std::move(action));
        } else if (viewChoice == 1) {
            EditorAction action{EditorActionType::CaptureKeyframeFromView};
            action.id   = camera->id;
            action.tick = originalTick;
            submit(std::move(action));
        }
    }

    int         tick         = originalTick;
    float const scale        = metrics::scale();
    float const labelWidth   = keyframeLabelWidth();
    auto const  yawLabel     = "playback.refactorEditor.details.yaw"_tr();
    auto const  pitchLabel   = "playback.refactorEditor.details.pitch"_tr();
    auto const  rollLabel    = "playback.refactorEditor.details.roll"_tr();
    bool const  supportsRoll = ports::platformHost().traits().supportsCameraRoll;
    if (camera->locked || !isFree) {
        sPositionDraft.clear();
        sRotationDraft.clear();
    } else if (key->second.lookAtEnabled) {
        sRotationDraft.clear();
    }
    if (camera->locked || !isCustomThird) {
        sThirdPersonOffsetDraft.clear();
        sThirdPersonRotationDraft.clear();
    }

    if (property::beginCard(
            "##card-kf-timing-lens",
            "playback.refactorEditor.details.cardTimingAndLens"_tr().c_str()
        )) {
        ImGui::BeginDisabled(camera->locked);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##keyframe-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.inspector.keyframeTick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(originalTick), [&] {
                ImGui::InputInt("##tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, std::max(0, project->totalTicks));
                    if (tick != originalTick && !camera->keysByTick.contains(tick)) {
                        EditorAction action{EditorActionType::MoveCameraKeyframe};
                        action.id            = camera->id;
                        action.tick          = originalTick;
                        action.secondaryTick = tick;
                        submit(std::move(action));
                        ctx.dispatch(state::editor::actions::FocusCameraKeyframe{camera->id, tick});
                    }
                }
            });
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();

        int const currentMode = static_cast<int>(key->second.mode);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.lensMode"_tr().c_str());
        drawLensModeChips("lens-mode", currentMode, false, [&](int modeIndex) {
            if (modeIndex == currentMode) return;
            EditorAction action{EditorActionType::SetKeyframeMode};
            action.id   = camera->id;
            action.tick = originalTick;
            action.kind = modeIndex;
            submit(std::move(action));
        });

        if (isPerson) {
            property::separator();
            if (isThirdPerson) {
                drawThirdPersonStyleChips(
                    "keyframe-3p-style",
                    key->second.thirdPersonCustom,
                    false,
                    [&](bool customThird) {
                        if (customThird == key->second.thirdPersonCustom) return;
                        EditorAction action{EditorActionType::SetKeyframeThirdPersonSettings};
                        action.id                          = camera->id;
                        action.tick                        = originalTick;
                        action.keyframe                    = key->second;
                        action.keyframe->thirdPersonCustom = customThird;
                        submit(std::move(action));
                    }
                );
            }
            if (!isCustomThird) {
                // The subject holds from this key until the next key on the same track (or end of replay).
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("%s", "playback.refactorEditor.details.personApplyHint"_tr().c_str());
                ImGui::PopTextWrapPos();
            }
            drawCompactSubjectPicker(
                "keyframe-subject",
                ctx,
                "playback.refactorEditor.details.keyframeSubject"_tr().c_str(),
                key->second.subject,
                false,
                [&](std::string pickedUuid) {
                    EditorAction action{EditorActionType::SetKeyframeSubject};
                    action.id          = camera->id;
                    action.tick        = originalTick;
                    action.secondaryId = std::move(pickedUuid);
                    submit(std::move(action));
                }
            );
        }
        ImGui::EndDisabled();
        property::endCard();
    }

    // Interpolated keyframes use explicit world pose and Look At controls.
    if (isFree) {
        std::string const lookAtBadge =
            key->second.lookAtEnabled ? "playback.refactorEditor.details.lookAtOverrideBadge"_tr() : std::string{};
        property::CardOptions transformOpts{};
        transformOpts.badgeText = lookAtBadge.empty() ? nullptr : lookAtBadge.c_str();
        if (property::beginCard(
                "##card-kf-transform",
                "playback.refactorEditor.details.cardTransform"_tr().c_str(),
                transformOpts
            )) {
            ImGui::BeginDisabled(camera->locked);

            float position[3] = {key->second.position.x, key->second.position.y, key->second.position.z};
            if (sPositionDraft.matches(camera->id, originalTick)) {
                position[0] = sPositionDraft.values[0];
                position[1] = sPositionDraft.values[1];
                position[2] = sPositionDraft.values[2];
            }
            bool       posEnded   = false;
            bool const posChanged = property::vec3InputRow(
                "position",
                "playback.refactorEditor.details.position"_tr().c_str(),
                position,
                0.05f,
                0.0f,
                0.0f,
                "%.3f",
                &posEnded
            );
            if (posChanged && !posEnded
                && std::ranges::all_of(position, [](float value) { return std::isfinite(value); })) {
                sPositionDraft.set(camera->id, originalTick, position);
            }
            if (posEnded) {
                sPositionDraft.clear();
                if (std::ranges::all_of(position, [](float value) { return std::isfinite(value); })) {
                    EditorAction action{EditorActionType::SetKeyframePosition};
                    action.id       = camera->id;
                    action.tick     = originalTick;
                    action.position = {position[0], position[1], position[2]};
                    submit(std::move(action));
                }
            } else if (!posChanged && !ImGui::IsAnyItemActive() && sPositionDraft.matches(camera->id, originalTick)) {
                sPositionDraft.clear();
            }

            float yawPitch[2] = {key->second.yaw, key->second.pitch};
            if (sRotationDraft.matches(camera->id, originalTick)) {
                yawPitch[0] = sRotationDraft.values[0];
                yawPitch[1] = sRotationDraft.values[1];
            }
            ImGui::Dummy({0.0f, 2.0f * scale});
            ImGui::BeginDisabled(key->second.lookAtEnabled);
            bool       rotEnded   = false;
            bool const rotChanged = property::vec2InputRow(
                "rotation-yp",
                "playback.refactorEditor.details.rotation"_tr().c_str(),
                yawLabel.c_str(),
                pitchLabel.c_str(),
                yawPitch,
                0.1f,
                0.0f,
                0.0f,
                "%.2f",
                &rotEnded
            );
            ImGui::EndDisabled();
            if (rotChanged && !rotEnded
                && std::ranges::all_of(yawPitch, [](float value) { return std::isfinite(value); })) {
                sRotationDraft.set(camera->id, originalTick, yawPitch);
            }
            if (rotEnded) {
                sRotationDraft.clear();
                if (std::ranges::all_of(yawPitch, [](float value) { return std::isfinite(value); })) {
                    EditorAction action{EditorActionType::SetKeyframeRotation};
                    action.id       = camera->id;
                    action.tick     = originalTick;
                    action.position = {yawPitch[0], yawPitch[1], key->second.roll};
                    submit(std::move(action));
                }
            } else if (!rotChanged && !ImGui::IsAnyItemActive() && sRotationDraft.matches(camera->id, originalTick)) {
                sRotationDraft.clear();
            }

            ImGui::Dummy({0.0f, 2.0f * scale});
            float roll      = key->second.roll;
            bool  rollEnded = false;
            ImGui::BeginDisabled(!supportsRoll);
            property::numericSliderRow(
                "##roll",
                rollLabel.c_str(),
                &roll,
                -180.0f,
                180.0f,
                1.0f,
                "%.1f\xC2\xB0",
                0.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &rollEnded
            );
            ImGui::EndDisabled();
            if (supportsRoll && rollEnded && std::isfinite(roll)) {
                bool const draft = sRotationDraft.matches(camera->id, originalTick);
                auto const pose  = rotationCommitValues(
                    key->second.yaw,
                    key->second.pitch,
                    roll,
                    draft,
                    draft ? sRotationDraft.values[0] : 0.0f,
                    draft ? sRotationDraft.values[1] : 0.0f
                );
                sRotationDraft.clear();
                EditorAction action{EditorActionType::SetKeyframeRotation};
                action.id       = camera->id;
                action.tick     = originalTick;
                action.position = {pose[0], pose[1], pose[2]};
                submit(std::move(action));
            }

            ImGui::Dummy({0.0f, 2.0f * scale});
            float fov      = key->second.fov;
            bool  fovEnded = false;
            property::numericSliderRow(
                "##fov",
                "playback.refactorEditor.details.fovLabel"_tr().c_str(),
                &fov,
                1.0f,
                179.0f,
                1.0f,
                "%.1f\xC2\xB0",
                70.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &fovEnded
            );
            if (fovEnded && std::isfinite(fov)) {
                EditorAction action{EditorActionType::SetKeyframeFov};
                action.id    = camera->id;
                action.tick  = originalTick;
                action.speed = std::clamp(fov, 1.0f, 179.0f);
                submit(std::move(action));
            }
            ImGui::EndDisabled();
            property::endCard();
        } else {
            sPositionDraft.clear();
            sRotationDraft.clear();
        }

        bool                  lookAtEnabled = key->second.lookAtEnabled;
        bool                  lookAtToggled = false;
        property::CardOptions lookAtOpts{};
        lookAtOpts.defaultOpen    = lookAtEnabled;
        lookAtOpts.collapsible    = true;
        lookAtOpts.toggleValue    = &lookAtEnabled;
        lookAtOpts.toggleChanged  = &lookAtToggled;
        lookAtOpts.toggleDisabled = camera->locked;
        bool const lookAtOpen     = property::beginCard(
            "##card-kf-lookat",
            "playback.refactorEditor.details.cardLookAt"_tr().c_str(),
            lookAtOpts
        );
        if (lookAtToggled) {
            EditorAction action{EditorActionType::SetKeyframeLookAt};
            action.id          = camera->id;
            action.tick        = originalTick;
            action.value       = lookAtEnabled;
            action.secondaryId = key->second.lookAtTarget;
            action.speed       = key->second.lookAtOffsetY;
            submit(std::move(action));
        }
        if (lookAtOpen) {
            ImGui::BeginDisabled(camera->locked || !key->second.lookAtEnabled);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.lookAtRotationHint"_tr().c_str());
            ImGui::PopTextWrapPos();

            float offsetY       = (mLookAtOffsetDragging && mLookAtOffsetDragCameraId == camera->id
                             && mLookAtOffsetDragTick == originalTick)
                                    ? mLookAtOffsetDragValue
                                    : key->second.lookAtOffsetY;
            bool  offsetEnded   = false;
            bool  offsetChanged = property::numericSliderRow(
                "##keyframe-lookat-offsety",
                "playback.refactorEditor.details.lookAtOffsetY"_tr().c_str(),
                &offsetY,
                -32.0f,
                32.0f,
                0.1f,
                "%.2f",
                0.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &offsetEnded
            );
            if (offsetChanged && !offsetEnded && std::isfinite(offsetY)) {
                mLookAtOffsetDragging     = true;
                mLookAtOffsetDragCameraId = camera->id;
                mLookAtOffsetDragTick     = originalTick;
                mLookAtOffsetDragValue    = std::clamp(offsetY, -32.0f, 32.0f);
            }
            if (offsetEnded && std::isfinite(offsetY)) {
                float const clamped   = std::clamp(offsetY, -32.0f, 32.0f);
                mLookAtOffsetDragging = false;
                mLookAtOffsetDragCameraId.clear();
                mLookAtOffsetDragTick = -1;
                if (std::abs(clamped - key->second.lookAtOffsetY) > 1e-5f) {
                    EditorAction action{EditorActionType::SetKeyframeLookAt};
                    action.id          = camera->id;
                    action.tick        = originalTick;
                    action.value       = true;
                    action.secondaryId = key->second.lookAtTarget;
                    action.speed       = clamped;
                    submit(std::move(action));
                }
            } else if (!offsetChanged && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && mLookAtOffsetDragging
                       && mLookAtOffsetDragCameraId == camera->id && mLookAtOffsetDragTick == originalTick) {
                mLookAtOffsetDragging = false;
                mLookAtOffsetDragCameraId.clear();
                mLookAtOffsetDragTick = -1;
            }

            drawCompactSubjectPicker(
                "keyframe-lookat",
                ctx,
                "playback.refactorEditor.details.lookAtTarget"_tr().c_str(),
                key->second.lookAtTarget,
                false,
                [&](std::string pickedUuid) {
                    EditorAction action{EditorActionType::SetKeyframeLookAt};
                    action.id          = camera->id;
                    action.tick        = originalTick;
                    action.value       = true;
                    action.secondaryId = std::move(pickedUuid);
                    action.speed       = key->second.lookAtOffsetY;
                    submit(std::move(action));
                }
            );
            ImGui::EndDisabled();
            property::endCard();
        } else if (mLookAtOffsetDragging && mLookAtOffsetDragCameraId == camera->id
                   && mLookAtOffsetDragTick == originalTick) {
            mLookAtOffsetDragging = false;
            mLookAtOffsetDragCameraId.clear();
            mLookAtOffsetDragTick = -1;
        }
    }

    if (isCustomThird) {
        if (property::beginCard(
                "##card-kf-orbit-lens",
                "playback.refactorEditor.details.cardOrbitAndLens"_tr().c_str()
            )) {
            ImGui::BeginDisabled(camera->locked);
            auto const submitThirdPerson = [&](state::editing::model::CameraKeyframe updated,
                                               bool                                  convertFollow = false) {
                EditorAction action{EditorActionType::SetKeyframeThirdPersonSettings};
                action.id       = camera->id;
                action.tick     = originalTick;
                action.value    = convertFollow;
                action.keyframe = std::move(updated);
                submit(std::move(action));
            };

            bool followRotation = key->second.thirdPersonFollowRotation;
            if (ImGui::Checkbox(
                    ("playback.refactorEditor.details.thirdPersonFollowRotation"_tr() + "##keyframe-3p-follow-rot")
                        .c_str(),
                    &followRotation
                )) {
                auto updated                      = key->second;
                updated.thirdPersonFollowRotation = followRotation;
                submitThirdPerson(std::move(updated), true);
            }
            bool collideBlocks = key->second.thirdPersonCollideBlocks;
            if (ImGui::Checkbox(
                    ("playback.refactorEditor.details.thirdPersonCollideBlocks"_tr() + "##keyframe-3p-collide").c_str(),
                    &collideBlocks
                )) {
                auto updated                     = key->second;
                updated.thirdPersonCollideBlocks = collideBlocks;
                submitThirdPerson(std::move(updated));
            }

            float distance      = key->second.thirdPersonDistance;
            bool  distanceEnded = false;
            property::numericSliderRow(
                "##keyframe-3p-distance",
                "playback.refactorEditor.details.thirdPersonDistance"_tr().c_str(),
                &distance,
                0.0f,
                32.0f,
                0.25f,
                "%.2f",
                4.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &distanceEnded,
                true
            );
            if (distanceEnded && std::isfinite(distance)) {
                auto updated                = key->second;
                updated.thirdPersonDistance = std::max(0.0f, distance);
                submitThirdPerson(std::move(updated));
            }

            ImGui::Dummy({0.0f, 2.0f * scale});
            float offset[3] = {
                key->second.thirdPersonOffset.x,
                key->second.thirdPersonOffset.y,
                key->second.thirdPersonOffset.z,
            };
            if (sThirdPersonOffsetDraft.matches(camera->id, originalTick)) {
                offset[0] = sThirdPersonOffsetDraft.values[0];
                offset[1] = sThirdPersonOffsetDraft.values[1];
                offset[2] = sThirdPersonOffsetDraft.values[2];
            }
            bool       offset3pEnded   = false;
            bool const offset3pChanged = property::vec3InputRow(
                "3p-offset",
                "playback.refactorEditor.details.thirdPersonOffset"_tr().c_str(),
                offset,
                0.05f,
                0.0f,
                0.0f,
                "%.3f",
                &offset3pEnded
            );
            if (offset3pChanged && !offset3pEnded
                && std::ranges::all_of(offset, [](float value) { return std::isfinite(value); })) {
                sThirdPersonOffsetDraft.set(camera->id, originalTick, offset);
            }
            if (offset3pEnded) {
                sThirdPersonOffsetDraft.clear();
                if (std::ranges::all_of(offset, [](float value) { return std::isfinite(value); })) {
                    auto updated              = key->second;
                    updated.thirdPersonOffset = {offset[0], offset[1], offset[2]};
                    submitThirdPerson(std::move(updated));
                }
            } else if (!offset3pChanged && !ImGui::IsAnyItemActive()
                       && sThirdPersonOffsetDraft.matches(camera->id, originalTick)) {
                sThirdPersonOffsetDraft.clear();
            }

            ImGui::Dummy({0.0f, 2.0f * scale});
            float yawPitch3p[2] = {key->second.thirdPersonYaw, key->second.thirdPersonPitch};
            if (sThirdPersonRotationDraft.matches(camera->id, originalTick)) {
                yawPitch3p[0] = sThirdPersonRotationDraft.values[0];
                yawPitch3p[1] = sThirdPersonRotationDraft.values[1];
            }
            bool       rot3pEnded   = false;
            bool const rot3pChanged = property::vec2InputRow(
                "3p-rotation-yp",
                "playback.refactorEditor.details.rotation"_tr().c_str(),
                yawLabel.c_str(),
                pitchLabel.c_str(),
                yawPitch3p,
                0.1f,
                0.0f,
                0.0f,
                "%.2f",
                &rot3pEnded
            );
            if (rot3pChanged && !rot3pEnded
                && std::ranges::all_of(yawPitch3p, [](float value) { return std::isfinite(value); })) {
                sThirdPersonRotationDraft.set(camera->id, originalTick, yawPitch3p);
            }
            if (rot3pEnded) {
                sThirdPersonRotationDraft.clear();
                if (std::ranges::all_of(yawPitch3p, [](float value) { return std::isfinite(value); })) {
                    auto updated             = key->second;
                    updated.thirdPersonYaw   = yawPitch3p[0];
                    updated.thirdPersonPitch = yawPitch3p[1];
                    submitThirdPerson(std::move(updated));
                }
            } else if (!rot3pChanged && !ImGui::IsAnyItemActive()
                       && sThirdPersonRotationDraft.matches(camera->id, originalTick)) {
                sThirdPersonRotationDraft.clear();
            }

            ImGui::Dummy({0.0f, 2.0f * scale});
            float roll3p      = key->second.thirdPersonRoll;
            bool  roll3pEnded = false;
            ImGui::BeginDisabled(!supportsRoll);
            property::numericSliderRow(
                "##keyframe-3p-roll",
                rollLabel.c_str(),
                &roll3p,
                -180.0f,
                180.0f,
                1.0f,
                "%.1f\xC2\xB0",
                0.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &roll3pEnded
            );
            ImGui::EndDisabled();
            if (supportsRoll && roll3pEnded && std::isfinite(roll3p)) {
                bool const draft = sThirdPersonRotationDraft.matches(camera->id, originalTick);
                auto const pose  = rotationCommitValues(
                    key->second.thirdPersonYaw,
                    key->second.thirdPersonPitch,
                    roll3p,
                    draft,
                    draft ? sThirdPersonRotationDraft.values[0] : 0.0f,
                    draft ? sThirdPersonRotationDraft.values[1] : 0.0f
                );
                sThirdPersonRotationDraft.clear();
                auto updated             = key->second;
                updated.thirdPersonYaw   = pose[0];
                updated.thirdPersonPitch = pose[1];
                updated.thirdPersonRoll  = pose[2];
                submitThirdPerson(std::move(updated));
            }

            ImGui::Dummy({0.0f, 2.0f * scale});
            float fov3p      = key->second.thirdPersonFov;
            bool  fov3pEnded = false;
            property::numericSliderRow(
                "##keyframe-3p-fov",
                "playback.refactorEditor.details.fovLabel"_tr().c_str(),
                &fov3p,
                1.0f,
                179.0f,
                1.0f,
                "%.1f\xC2\xB0",
                70.0f,
                ctx.uiMetrics.enableAntiDriftNumeric,
                &fov3pEnded
            );
            if (fov3pEnded && std::isfinite(fov3p)) {
                auto updated           = key->second;
                updated.thirdPersonFov = std::clamp(fov3p, 1.0f, 179.0f);
                submitThirdPerson(std::move(updated));
            }
            ImGui::EndDisabled();
            property::endCard();
        } else {
            sThirdPersonOffsetDraft.clear();
            sThirdPersonRotationDraft.clear();
        }
    }

    if (isFree || isCustomThird) {
        if (property::beginCard(
                "##card-kf-transition",
                "playback.refactorEditor.details.cardTransition"_tr().c_str()
            )) {
            ImGui::BeginDisabled(camera->locked);
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
            if (ImGui::BeginTable(
                    "##keyframe-transition-properties",
                    2,
                    ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
                )) {
                ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
                ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
                drawKeyframeInterpolationRows(ctx, *camera, originalTick, key->second);
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();

            property::separator();
            bool ignoreClipSpeed = key->second.ignoreClipSpeed;
            if (ImGui::Checkbox("playback.refactorEditor.details.ignoreClipSpeed"_tr().c_str(), &ignoreClipSpeed)) {
                EditorAction action{EditorActionType::SetKeyframeIgnoreClipSpeed};
                action.id    = camera->id;
                action.tick  = originalTick;
                action.value = ignoreClipSpeed;
                submit(std::move(action));
            }
            widgets::itemTooltip("playback.refactorEditor.details.ignoreClipSpeedHint"_tr().c_str());
            ImGui::EndDisabled();
            property::endCard();
        } else if (mBezierDragHandle != 0 && mBezierDragCameraId == camera->id && mBezierDragTick == originalTick) {
            mBezierDragHandle = 0;
        }
    }

    property::beginDangerFooter();
    if (cutCount > 0) {
        drawMixedCutsFooter(
            ctx,
            {
                {camera->id, originalTick, std::nullopt}
        },
            1,
            !camera->locked
        );
    } else {
        if (property::actionButton(
                "playback.refactorEditor.details.deleteKeyframe"_tr().c_str(),
                !camera->locked,
                property::ButtonVariant::Danger,
                ICON_TRASH
            )) {
            EditorAction action{EditorActionType::DeleteCameraKeyframe};
            action.id   = camera->id;
            action.tick = originalTick;
            submit(std::move(action));
        }
    }
    if (camera->locked) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.cameraLocked"_tr().c_str());
        ImGui::PopTextWrapPos();
    }
    property::endDangerFooter();
    return true;
}

bool DetailsPanel::drawMarker(EditorFrameContext const& ctx) {
    auto const  project   = ctx.state.project;
    auto const& selection = ctx.selection;

    auto const* selected = selection.getAs<state::editing::model::SelectedMarker>();
    if (!selected) {
        mMarkerLabelId.clear();
        mMarkerLabelEditing = false;
        return false;
    }

    auto const* marker = findById(project->markers, selected->markerId);
    if (!marker) {
        mMarkerLabelId.clear();
        mMarkerLabelEditing = false;
        property::beginInspector(
            "playback.refactorEditor.details.marker"_tr(),
            "playback.refactorEditor.details.markerMissing"_tr()
        );
        ImGui::TextDisabled("%s", "playback.refactorEditor.details.markerMissing"_tr().c_str());
        return true;
    }

    std::string const title     = marker->label.empty() ? "playback.refactorEditor.details.marker"_tr() : marker->label;
    std::string const subtitle  = formatTick(marker->tick) + " (#" + std::to_string(marker->tick) + ")";
    std::string const badgeText = "playback.refactorEditor.details.marker"_tr();
    property::InspectorHeaderOptions headerOpts{};
    headerOpts.badgeText       = badgeText;
    headerOpts.badgeColor      = theme::kWarning;
    headerOpts.rightSlotWidth  = property::inspectorHeaderIconSlotWidth(1);
    headerOpts.renderRightSlot = [&] { drawSeekHeaderSlot(ctx, marker->tick); };
    property::beginInspector(title, subtitle, headerOpts);

    if (property::beginCard("##card-marker-timing", "playback.refactorEditor.details.cardTiming"_tr().c_str())) {
        if (mMarkerLabelId != marker->id || !mMarkerLabelEditing) {
            mMarkerLabelId     = marker->id;
            mMarkerLabelBuffer = {};
            marker->label.copy(mMarkerLabelBuffer.data(), mMarkerLabelBuffer.size() - 1);
        }
        float const scale      = metrics::scale();
        float const labelWidth = measureLabelColumn({
            "playback.refactorEditor.details.nameLabel"_tr(),
            "playback.refactorEditor.details.tick"_tr(),
        });
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f * scale, 4.0f * scale});
        if (ImGui::BeginTable(
                "##marker-properties",
                2,
                ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX
            )) {
            ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, labelWidth);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.nameLabel"_tr().c_str());
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputText("##marker-label", mMarkerLabelBuffer.data(), mMarkerLabelBuffer.size());
            mMarkerLabelEditing = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                std::string label = mMarkerLabelBuffer.data();
                if (!label.empty() && label != marker->label) {
                    EditorAction action{EditorActionType::RenameMarker};
                    action.id   = marker->id;
                    action.name = std::move(label);
                    ctx.submitAction(std::move(action));
                } else {
                    mMarkerLabelBuffer = {};
                    marker->label.copy(mMarkerLabelBuffer.data(), mMarkerLabelBuffer.size() - 1);
                }
            } else if (ImGui::IsItemDeactivated()) {
                mMarkerLabelEditing = false;
            }

            int tick = marker->tick;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.details.tick"_tr().c_str());
            ImGui::TableNextColumn();
            drawInputWithHint(formatTick(marker->tick), [&] {
                ImGui::InputInt("##marker-tick", &tick, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    tick = std::clamp(tick, 0, ctx.state.totalTicks);
                    if (tick != marker->tick) {
                        EditorAction action{EditorActionType::MoveMarker};
                        action.id   = marker->id;
                        action.tick = tick;
                        ctx.submitAction(std::move(action));
                    }
                }
            });

            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
        property::endCard();
    } else {
        mMarkerLabelEditing = false;
    }

    property::beginDangerFooter();
    if (property::actionButton(
            "playback.refactorEditor.details.deleteMarker"_tr().c_str(),
            true,
            property::ButtonVariant::Danger,
            ICON_TRASH
        )) {
        EditorAction action{EditorActionType::DeleteMarker};
        action.id = marker->id;
        ctx.submitAction(std::move(action));
        ctx.selection.clear();
    }
    property::endDangerFooter();
    return true;
}

} // namespace playback::editor::ui

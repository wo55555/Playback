#include "ExportPage.h"

#include "InspectorCards.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportNormalize.h"
#include "playback/exporting/ExportSummary.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/ShellUtils.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace playback::editor::ui {

using namespace playback::i18n::literals;
using namespace export_page_detail;

namespace ex = playback::exporting;

namespace {

// The export range colour from the timeline, used only for the range line's mark and the range bar.
constexpr ImU32       kRangeGold  = IM_COL32(0xe0, 0xb0, 0x40, 0xff);
constexpr auto const& kFpsPresets = ex::ExportFpsChoices;
// From this many scenes on, the scene chips get 全选 / 清空 buttons.
constexpr std::size_t kManySceneChips = 3;

struct ResolutionPreset {
    char const* label;
    uint32_t    width;
    uint32_t    height;
};
constexpr ResolutionPreset kResolutionPresets[] = {
    {"720p",  1280, 720 },
    {"1080p", 1920, 1080},
    {"1440p", 2560, 1440},
    {"4K",    3840, 2160},
};

constexpr ex::ExportVideoCodec kCodecs[] = {
    ex::ExportVideoCodec::H264,
    ex::ExportVideoCodec::H265,
    ex::ExportVideoCodec::Av1,
    ex::ExportVideoCodec::Vp9,
    ex::ExportVideoCodec::ProRes,
    ex::ExportVideoCodec::Gif,
    ex::ExportVideoCodec::Png,
};
constexpr ex::ExportEncoderBackend kBackends[] = {
    ex::ExportEncoderBackend::Auto,
    ex::ExportEncoderBackend::Software,
    ex::ExportEncoderBackend::Nvenc,
    ex::ExportEncoderBackend::Amf,
    ex::ExportEncoderBackend::Qsv,
    ex::ExportEncoderBackend::MediaFoundation,
    ex::ExportEncoderBackend::MediaCodec,
};
constexpr ex::AudioCodec kAudioCodecs[]         = {ex::AudioCodec::Aac, ex::AudioCodec::Opus, ex::AudioCodec::Flac};
constexpr uint32_t       kAudioBitrates[]       = {128, 192, 256, 320};
constexpr uint32_t       kTimelapseIntervals[]  = {50, 250, 1000, 5000, 60000};
constexpr char const*    kTimelapseLabels[]     = {"0.05s", "0.25s", "1s", "5s", "60s"};
constexpr uint32_t       kSsaaFactors[]         = {1, 2, 4};
constexpr char const*    kSsaaLabels[]          = {"1x", "2x", "4x"};
constexpr int            kMaxExportFps          = ex::MaxExportFps;
constexpr std::size_t    kExportNameBufferBytes = 128;

std::string backendLabel(ex::ExportEncoderBackend backend) {
    switch (backend) {
    case ex::ExportEncoderBackend::Auto:
        return "playback.refactorEditor.export.backendAuto"_tr();
    case ex::ExportEncoderBackend::Software:
        return trKey(ex::summarySoftwareLangKey());
    case ex::ExportEncoderBackend::Nvenc:
        return "NVENC";
    case ex::ExportEncoderBackend::Amf:
        return "AMF";
    case ex::ExportEncoderBackend::Qsv:
        return "Quick Sync";
    case ex::ExportEncoderBackend::MediaCodec:
        return "MediaCodec";
    case ex::ExportEncoderBackend::MediaFoundation:
    default:
        return "Media Foundation";
    }
}

// The short encoder name for the quality line: the hardware family, or the FFmpeg encoder without "lib".
std::string encoderShortName(std::string const& encoderName) {
    auto const backend = ex::backendOfEncoder(encoderName);
    if (backend != ex::ExportEncoderBackend::Software && backend != ex::ExportEncoderBackend::Auto) {
        return backendLabel(backend);
    }
    return encoderName.starts_with("lib") ? encoderName.substr(3) : encoderName;
}

template <class T, class LabelFn, class ReasonFn>
bool reasonCombo(char const* id, std::span<T const> values, T& current, LabelFn&& label, ReasonFn&& reason) {
    bool              changed = false;
    std::string const preview = label(current);
    if (widgets::beginCombo(id, preview.c_str())) {
        for (std::size_t i = 0; i < values.size(); ++i) {
            T const           value = values[i];
            char const* const why   = reason(value);
            ImGui::PushID(static_cast<int>(i));
            ImGui::BeginDisabled(why != nullptr);
            if (ImGui::Selectable(label(value).c_str(), value == current) && value != current) {
                current = value;
                changed = true;
            }
            ImGui::EndDisabled();
            if (why) widgets::itemTooltip(trKey(why).c_str());
            ImGui::PopID();
        }
        widgets::endCombo();
    }
    return changed;
}

bool clampedIntInput(char const* id, uint32_t& value, int minimum, int maximum) {
    int current = static_cast<int>(value);
    if (!ImGui::InputInt(id, &current, 0, 0)) return false;
    value = static_cast<uint32_t>(std::clamp(current, minimum, maximum));
    return true;
}

void drawRangeMark() {
    float const  scale = metrics::scale();
    ImVec2 const pos   = ImGui::GetCursorScreenPos();
    float const  lineH = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddRectFilled(
        {pos.x, pos.y + 3.0f * scale},
        {pos.x + 3.0f * scale, pos.y + lineH - 3.0f * scale},
        kRangeGold,
        1.5f * scale
    );
    ImGui::SetCursorScreenPos({pos.x + 9.0f * scale, pos.y});
}

// Slim bar showing the chosen range against the whole replay, with the playhead marked.
// Returns the tick to seek to when a click or drag ends; `dragTick` follows the mouse while scrubbing.
std::optional<int> rangePreview(int start, int end, int current, int total, float width, int& dragTick) {
    float const  h       = 6.0f * metrics::scale();
    float const  w       = std::max(1.0f, width);
    float const  slotH   = ImGui::GetFrameHeight();
    ImVec2 const slot    = ImGui::GetCursorScreenPos();
    bool const   pressed = ImGui::InvisibleButton("##export-range-bar", {w, slotH});
    bool const   hovered = ImGui::IsItemHovered();
    bool const   active  = ImGui::IsItemActive();
    if (hovered && total > 0) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    widgets::itemTooltip("playback.refactorEditor.export.rangePreviewHint"_tr().c_str());

    ImVec2 const min{slot.x, slot.y + (slotH - h) * 0.5f};
    auto*        drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(min, {min.x + w, min.y + h}, theme::kInputBg, h * 0.5f);
    if (total <= 0) {
        dragTick = -1;
        return std::nullopt;
    }

    auto const tickFromMouse = [&]() {
        float const t = std::clamp((ImGui::GetMousePos().x - min.x) / w, 0.0f, 1.0f);
        return std::clamp(static_cast<int>(std::lround(t * static_cast<float>(total))), 0, total);
    };

    std::optional<int> committedTick;
    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) dragTick = tickFromMouse();
    if (ImGui::IsItemDeactivated()) {
        if (dragTick >= 0 && !ImGui::IsKeyPressed(ImGuiKey_Escape, false)) committedTick = dragTick;
        dragTick = -1;
    } else if (pressed && dragTick < 0 && !ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        committedTick = tickFromMouse();
    } else if (!active && dragTick >= 0) {
        dragTick = -1;
    }

    auto const at = [&](int tick) {
        return min.x + w * static_cast<float>(std::clamp(tick, 0, total)) / static_cast<float>(total);
    };
    if (end > start) drawList->AddRectFilled({at(start), min.y}, {at(end), min.y + h}, kRangeGold, h * 0.5f);
    float const px = at(dragTick >= 0 ? dragTick : current);
    drawList->AddLine({px, min.y - 2.0f}, {px, min.y + h + 2.0f}, theme::kPlayhead, 2.0f);
    return committedTick;
}

} // namespace

void ExportPage::drawRangeCard(EditorFrameContext const& ctx) {
    auto const&       state   = ctx.state;
    auto const&       project = *state.project;
    auto&             s       = mState.settings;
    std::string const title   = "playback.refactorEditor.export.cardRange"_tr();
    if (!beginCollapsibleCard({"##export-range", title.c_str()}, mRangeOpen)) return;

    auto const       orderedClips = state::editing::ClipOps::collectAllClipsWithCamera(project);
    std::array const labels{
        "playback.refactorEditor.export.rangeEnabledClips"_tr(),
        "playback.refactorEditor.export.rangeSequenceInOut"_tr(),
        "playback.refactorEditor.export.rangeSingleClip"_tr(),
    };
    char const* const scenesReason =
        mState.sceneScope == 1 ? "playback.refactorEditor.export.disabledRangeScenes" : nullptr;
    std::array const reasons{
        static_cast<char const*>(nullptr),
        scenesReason,
        scenesReason           ? scenesReason
        : orderedClips.empty() ? "playback.refactorEditor.export.disabledSingleClipNone"
                               : nullptr,
    };
    std::array const shortLabels{
        "playback.refactorEditor.export.rangeEnabledClipsShort"_tr(),
        "playback.refactorEditor.export.rangeSequenceInOutShort"_tr(),
        "playback.refactorEditor.export.rangeSingleClipShort"_tr(),
    };
    int mode = static_cast<int>(s.rangeMode);
    if (segmented("##range-mode", labels, mode, reasons, shortLabels)) {
        s.rangeMode = static_cast<ex::ExportRangeMode>(mode);
    }

    auto const& scenes = project.scenes;
    if (scenes.size() > 1) {
        float const scale  = metrics::scale();
        float const gap    = 4.0f * scale;
        float const availW = ImGui::GetContentRegionAvail().x;
        float       usedW  = 0.0f;
        auto const  chip   = [&](std::string const& label, bool active) {
            float const w = ImGui::CalcTextSize(label.c_str()).x + 16.0f * scale;
            if (usedW > 0.0f && usedW + gap + w <= availW) ImGui::SameLine(0.0f, gap);
            else usedW = 0.0f;
            usedW += (usedW > 0.0f ? gap : 0.0f) + w;
            return property::choiceChip(label.c_str(), active, w);
        };
        if (chip("playback.refactorEditor.export.scopeActiveScene"_tr() + "##scene-active", mState.sceneScope == 0)) {
            mState.sceneScope = 0;
            mState.selectedSceneIds.clear();
        }
        for (std::size_t i = 0; i < scenes.size(); ++i) {
            auto const&       scene = scenes[i];
            auto const        it    = std::ranges::find(mState.selectedSceneIds, scene.id);
            bool const        on    = mState.sceneScope == 1 && it != mState.selectedSceneIds.end();
            std::string const label =
                ex::exportSceneLabel(scene.name, "playback.refactorEditor.export.sceneFallback"_tr(i + 1)) + "##scene-"
                + scene.id;
            if (chip(label, on)) {
                if (on) mState.selectedSceneIds.erase(it);
                else {
                    if (mState.sceneScope == 0) mState.selectedSceneIds.clear();
                    mState.selectedSceneIds.push_back(scene.id);
                }
                mState.sceneScope = mState.selectedSceneIds.empty() ? 0 : 1;
                if (mState.sceneScope == 1) s.rangeMode = ex::ExportRangeMode::EnabledClips;
            }
        }
        if (scenes.size() >= kManySceneChips) {
            std::string const all    = "playback.refactorEditor.export.selectAllScenes"_tr();
            std::string const none   = "playback.refactorEditor.export.clearScenes"_tr();
            bool const        allOn  = mState.sceneScope == 1 && mState.selectedSceneIds.size() == scenes.size();
            bool const        noneOn = mState.sceneScope == 0;
            float const       allW   = ImGui::CalcTextSize(all.c_str()).x + 16.0f * scale;
            float const       noneW  = ImGui::CalcTextSize(none.c_str()).x + 16.0f * scale;
            float const       rowW   = ImGui::GetContentRegionAvail().x;
            bool const        stack  = allW + gap + noneW > rowW;
            if (!stack) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rowW - allW - gap - noneW);
            ImGui::BeginDisabled(allOn);
            if (property::choiceChip((all + "##scenes-all").c_str(), false, stack ? -1.0f : allW)) {
                mState.selectedSceneIds.clear();
                for (auto const& scene : scenes) mState.selectedSceneIds.push_back(scene.id);
                mState.sceneScope = 1;
                s.rangeMode       = ex::ExportRangeMode::EnabledClips;
            }
            ImGui::EndDisabled();
            if (allOn) widgets::itemTooltip("playback.refactorEditor.export.scenesAllSelected"_tr().c_str());
            if (!stack) ImGui::SameLine(0.0f, gap);
            ImGui::BeginDisabled(noneOn);
            if (property::choiceChip((none + "##scenes-none").c_str(), false, stack ? -1.0f : noneW)) {
                mState.selectedSceneIds.clear();
                mState.sceneScope = 0;
            }
            ImGui::EndDisabled();
            if (noneOn) widgets::itemTooltip("playback.refactorEditor.export.scenesNoneSelected"_tr().c_str());
        }
    }
    int const totalTicks = std::max(0, state.totalTicks);

    if (s.rangeMode == ex::ExportRangeMode::SingleClip && !orderedClips.empty()) {
        rowLabel("playback.refactorEditor.export.singleClip"_tr().c_str());
        std::string preview;
        for (std::size_t i = 0; i < orderedClips.size(); ++i) {
            if (orderedClips[i].clip && orderedClips[i].clip->id == mState.singleClipId)
                preview = orderedClips[i].clip->name;
        }
        if (widgets::beginCombo("##export-single-clip", preview.c_str())) {
            for (std::size_t i = 0; i < orderedClips.size(); ++i) {
                auto const* clip = orderedClips[i].clip;
                if (!clip) continue;
                ImGui::PushID(static_cast<int>(i));
                std::string const name =
                    clip->name.empty() ? "playback.refactorEditor.defaults.clip"_tr(i + 1) : clip->name;
                if (ImGui::Selectable(name.c_str(), clip->id == mState.singleClipId)) mState.singleClipId = clip->id;
                ImGui::PopID();
            }
            widgets::endCombo();
        }
    } else if (s.rangeMode == ex::ExportRangeMode::SequenceInOut) {
        int const   start = static_cast<int>(s.startTick);
        int const   end   = static_cast<int>(s.endTick);
        float const gap   = 4.0f * metrics::scale();
        float const halfW = std::floor((ImGui::GetContentRegionAvail().x - gap) * 0.5f);
        if (property::choiceChip(
                ("playback.refactorEditor.export.startRangeChip"_tr(widgets::formatTick(start)) + "##export-in")
                    .c_str(),
                state.currentTick == start,
                halfW,
                theme::kTextDim
            )) {
            if (mModalCompact) {
                ctx.dispatch(
                    state::editor::actions::OpenTickInput{
                        state::editor::TickInputTarget::ExportIn,
                        start,
                        0,
                        totalTicks
                    }
                );
            } else {
                ctx.dispatch(state::editor::actions::SeekTo{start});
            }
        }
        widgets::itemTooltip("playback.refactorEditor.timeline.jumpToInPoint"_tr().c_str());
        ImGui::SameLine(0.0f, gap);
        if (property::choiceChip(
                ("playback.refactorEditor.export.endRangeChip"_tr(widgets::formatTick(end)) + "##export-out").c_str(),
                state.currentTick == end,
                -1.0f,
                theme::kTextDim
            )) {
            if (mModalCompact) {
                ctx.dispatch(
                    state::editor::actions::OpenTickInput{state::editor::TickInputTarget::ExportOut, end, 0, totalTicks}
                );
            } else {
                ctx.dispatch(state::editor::actions::SeekTo{end});
            }
        }
        widgets::itemTooltip("playback.refactorEditor.timeline.jumpToOutPoint"_tr().c_str());

        // Typed ticks apply as they are entered; an in point past the out point moves the out point to the end,
        // like marking the in point on the timeline does.
        std::string const usePlayhead = "playback.refactorEditor.export.usePlayhead"_tr();
        std::string const jumpToFrame = "playback.refactorEditor.export.jumpToFrame"_tr();
        auto const        tickRow     = [&](char const* labelKey, char const* id, bool isIn) {
            rowLabel(trKey(labelKey).c_str());
            float const btnW   = metrics::iconButton();
            float const fieldW = std::max(1.0f, ImGui::GetContentRegionAvail().x - 2.0f * (btnW + gap));
            float const stepsW = 2.0f * (ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x)
                               + ImGui::CalcTextSize("000000").x + ImGui::GetStyle().FramePadding.x * 2.0f;
            bool const steps = fieldW >= stepsW;
            ImGui::SetNextItemWidth(fieldW);
            ImGui::PushID(id);
            int        value = isIn ? start : end;
            bool const typed = ImGui::InputInt(
                "##tick",
                &value,
                steps ? 1 : 0,
                steps ? 10 : 0,
                ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll
            );
            // The field shows the stored tick again once a frame, so the last typed value is kept for the frame the
            // field is left on.
            bool const left  = ImGui::IsItemDeactivatedAfterEdit();
            int&       draft = isIn ? mTickDraftIn : mTickDraftOut;
            if (typed) draft = value;
            if (typed || left) {
                if (auto const range = ex::editedTickRange({start, end}, totalTicks, isIn, draft, left)) {
                    ctx.dispatch(
                        state::editor::actions::SetExportRange{
                            range->in >= 0 ? std::optional<int>(range->in) : std::nullopt,
                            range->out >= 0 ? std::optional<int>(range->out) : std::nullopt
                        }
                    );
                }
            }
            ImGui::SameLine(0.0f, gap);
            if (widgets::iconButton("##use-playhead", ICON_CLOCK, usePlayhead.c_str())) {
                ctx.dispatch(state::editor::actions::MarkExportPoint{isIn, ctx.state.currentTick});
            }
            ImGui::SameLine(0.0f, gap);
            if (widgets::iconButton("##jump", ICON_EYE, jumpToFrame.c_str())) {
                ctx.dispatch(state::editor::actions::SeekTo{isIn ? start : end});
            }
            ImGui::PopID();
        };
        tickRow("playback.refactorEditor.export.startTick", "##export-start-tick", true);
        tickRow("playback.refactorEditor.export.endTick", "##export-end-tick", false);
    }

    if (s.rangeMode != ex::ExportRangeMode::SingleClip) {
        rowLabel("playback.refactorEditor.export.multiClipOutput"_tr().c_str());
        std::array const outputLabels{
            "playback.refactorEditor.export.mergeClips"_tr(),
            "playback.refactorEditor.export.separateClips"_tr(),
        };
        std::array<char const*, 2> const noReasons{};
        int                              split = mState.splitClips ? 1 : 0;
        if (segmented("##split-clips", outputLabels, split, noReasons)) mState.splitClips = split == 1;
        widgets::itemTooltip("playback.refactorEditor.export.multiClipOutputHint"_tr().c_str());
    }

    if (mTimelineValid) {
        double const seconds = static_cast<double>(mFrameCount) / static_cast<double>(fps());
        std::string  line    = "playback.refactorEditor.export.rangeDuration"_tr(seconds, mFrameCount);
        if (mJobs.size() > 1) line += " · " + "playback.refactorEditor.export.rangeFiles"_tr(mJobs.size());
        drawRangeMark();
        drawFittedHint(line);
    } else {
        drawWrappedHint("playback.refactorEditor.export.invalidTimeline"_tr());
    }

    if (s.rangeMode == ex::ExportRangeMode::SequenceInOut) {
        float const       scale  = metrics::scale();
        float const       gap    = 4.0f * scale;
        std::string const full   = "playback.refactorEditor.export.fullRange"_tr();
        float const       chipW  = ImGui::CalcTextSize(full.c_str()).x + 16.0f * scale;
        float const       chipH  = std::round(ImGui::GetFontSize() + 8.0f * scale);
        float const       avail  = ImGui::GetContentRegionAvail().x;
        bool const        stack  = avail - chipW - gap < 80.0f * scale;
        int const         start  = static_cast<int>(s.startTick);
        int const         end    = static_cast<int>(s.endTick);
        float const       rowY   = ImGui::GetCursorPosY();
        bool const        isFull = start == 0 && end == totalTicks;
        if (auto const seekTick = rangePreview(
                start,
                end,
                state.currentTick,
                totalTicks,
                stack ? avail : avail - chipW - gap,
                mRangeDragTick
            )) {
            ctx.dispatch(state::editor::actions::SeekTo{*seekTick});
        }
        if (!stack) {
            ImGui::SameLine(0.0f, gap);
            ImGui::SetCursorPosY(rowY + std::max(0.0f, (ImGui::GetFrameHeight() - chipH) * 0.5f));
        }
        ImGui::BeginDisabled(isFull);
        if (property::choiceChip((full + "##export-full-range").c_str(), false, stack ? -1.0f : chipW)) {
            ctx.dispatch(state::editor::actions::ClearExportRange{});
        }
        ImGui::EndDisabled();
        if (isFull) widgets::itemTooltip("playback.refactorEditor.export.fullRangeActive"_tr().c_str());
    }
    endCollapsibleCard();
}

void ExportPage::drawVideoCard(EditorFrameContext const& ctx) {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.tabVideo"_tr();
    if (!beginCollapsibleCard({"##export-video", title.c_str()}, mVideoOpen)) return;
    bool const supportsVideo =
        ctx.state.capabilities.ffmpegVideoExport && ports::platformHost().traits().supportsVideoEncoding;
    float const scale = metrics::scale();
    float const h     = metrics::control();

    if (supportsVideo) {
        {
            float const startX  = ImGui::GetCursorPosX();
            float const avail   = ImGui::GetContentRegionAvail().x;
            bool const  stacked = rowStacks(avail);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", "playback.refactorEditor.export.format"_tr().c_str());
            ImGui::SameLine(0.0f, 4.0f * scale);
            pushButtonColors(mFormatTableOpen);
            if (ImGui::Button("?##export-format-table", {h, h})) mFormatTableOpen = !mFormatTableOpen;
            ImGui::PopStyleColor(4);
            mFormatButtonMin = ImGui::GetItemRectMin();
            mFormatButtonMax = ImGui::GetItemRectMax();
            if (!mFormatTableOpen)
                widgets::itemTooltip("playback.refactorEditor.export.formatTableButton"_tr().c_str());
            float const controlX = stacked ? startX : startX + labelColumn(avail);
            setControlRow(startX, controlX);
            if (!stacked) ImGui::SameLine(controlX);
            ImGui::SetNextItemWidth(-FLT_MIN);
        }
        if (reasonCombo<ex::ExportContainer>(
                "##export-container",
                kContainers,
                s.container,
                containerLabel,
                [&](ex::ExportContainer container) -> char const* {
                    return !supportsVideo && container != ex::ExportContainer::PngSequence
                             ? "playback.refactorEditor.export.ffmpegUnavailable"
                             : nullptr;
                }
            )) {
            settingsChanged();
        }

        rowLabel("playback.refactorEditor.export.videoCodec"_tr().c_str());
        if (reasonCombo<ex::ExportVideoCodec>(
                "##export-codec",
                kCodecs,
                s.videoCodec,
                [](ex::ExportVideoCodec codec) { return std::string(ex::codecDisplayName(codec)); },
                [&](ex::ExportVideoCodec codec) { return ex::videoCodecDisabledReason(s.container, codec); }
            )) {
            mState.codecChoice.video = s.videoCodec;
            settingsChanged();
        }
        // Each note sits under the row whose value it describes, such as the backend note under the encoder row.
        auto const drawNormalizeNotes = [&](std::initializer_list<ex::NormalizeChange> rowChanges) {
            if (!mState.normalizeNote.visible()) return;
            // One short line per change in the control column; the full sentence is in the tooltip.
            constexpr std::array kAudioNames{"AAC", "Opus", "FLAC"};
            for (auto const change : mState.normalizeNote.changes) {
                if (std::ranges::find(rowChanges, change) == rowChanges.end()) continue;
                std::string line;
                if (change == ex::NormalizeChange::VideoCodec) {
                    line = "playback.refactorEditor.export.normalizeVideoCodecTo"_tr(
                        std::string(ex::codecDisplayName(s.videoCodec))
                    );
                } else if (change == ex::NormalizeChange::AudioCodec) {
                    line = "playback.refactorEditor.export.normalizeAudioCodecTo"_tr(
                        std::string(kAudioNames[static_cast<std::size_t>(s.audioCodec) % kAudioNames.size()])
                    );
                } else if (change == ex::NormalizeChange::Backend) {
                    line = s.encoder == ex::ExportEncoderBackend::Auto
                             ? "playback.refactorEditor.export.normalizeBackendShort"_tr()
                             : "playback.refactorEditor.export.normalizeBackendTo"_tr(backendLabel(s.encoder));
                } else {
                    line = trKey(ex::normalizeChangeLangKey(change));
                }
                alignControl();
                drawWrappedHint(line);
                widgets::itemTooltip(trKey(ex::normalizeChangeLangKey(change)).c_str());
            }
        };
        drawNormalizeNotes(
            {ex::NormalizeChange::VideoCodec,
             ex::NormalizeChange::AudioCodec,
             ex::NormalizeChange::TransparentBackground}
        );

        rowLabel("playback.refactorEditor.export.encoder"_tr().c_str());
        if (reasonCombo<ex::ExportEncoderBackend>(
                "##export-encoder",
                kBackends,
                s.encoder,
                backendLabel,
                [&](ex::ExportEncoderBackend backend) {
                    return ex::backendDisabledReason(s.videoCodec, backend, mCaps);
                }
            )) {
            mState.codecChoice.encoder = s.encoder;
            settingsChanged();
        }
        drawNormalizeNotes({ex::NormalizeChange::Backend});
        alignControl();
        bool const hardwareExists = std::ranges::any_of(kBackends, [&](ex::ExportEncoderBackend backend) {
            return backend != ex::ExportEncoderBackend::Auto && backend != ex::ExportEncoderBackend::Software
                && !std::string_view(ex::encoderNameFor(s.videoCodec, backend)).empty();
        });
        if (!hardwareExists) {
            drawWrappedHint("playback.refactorEditor.export.encoderFormatSoftwareOnly"_tr());
        } else if (!mCaps) {
            drawWrappedHint("playback.refactorEditor.export.encoderDetecting"_tr());
        } else if (auto const hardware = ex::availableBackends(s.videoCodec, *mCaps);
                   std::ranges::any_of(hardware, [](ex::ExportEncoderBackend backend) {
                       return backend != ex::ExportEncoderBackend::Software;
                   })) {
            std::string const separator = "playback.refactorEditor.export.encoderListSeparator"_tr();
            std::string       names;
            int               count = 0;
            for (auto const backend : hardware) {
                if (backend == ex::ExportEncoderBackend::Software) continue;
                if (!names.empty()) names += separator;
                names += backendLabel(backend);
                ++count;
            }
            // One line: the names when they fit, otherwise the count with the names in a tooltip.
            std::string const full = "playback.refactorEditor.export.encoderDetected"_tr(names);
            if (ImGui::CalcTextSize(full.c_str()).x <= ImGui::GetContentRegionAvail().x) {
                ImGui::TextDisabled("%s", full.c_str());
            } else {
                drawFittedHint(
                    "playback.refactorEditor.export.encoderDetectedCount"_tr(std::to_string(count)),
                    names.c_str()
                );
            }
        } else if (std::ranges::any_of(kCodecs, [&](ex::ExportVideoCodec codec) {
                       return std::ranges::any_of(
                           ex::availableBackends(codec, *mCaps),
                           [](ex::ExportEncoderBackend backend) {
                               return backend != ex::ExportEncoderBackend::Software;
                           }
                       );
                   })) {
            drawWrappedHint(
                "playback.refactorEditor.export.encoderNoHardwareForCodec"_tr(
                    std::string(ex::codecDisplayName(s.videoCodec))
                )
            );
        } else {
            drawWrappedHint("playback.refactorEditor.export.encoderSoftwareOnly"_tr());
        }

        std::string const encoderName = ex::resolvedEncoderName(s, mCaps);
        rowLabel("playback.refactorEditor.export.quality"_tr().c_str());
        {
            std::array const labels{
                "playback.refactorEditor.export.qualityLow"_tr(),
                "playback.refactorEditor.export.qualityMedium"_tr(),
                "playback.refactorEditor.export.qualityHigh"_tr(),
                "playback.refactorEditor.export.qualityLossless"_tr(),
            };
            std::array<char const*, 4> reasons{};
            for (std::size_t i = 0; i < reasons.size(); ++i) {
                reasons[i] = ex::qualityDisabledReason(s.videoCodec, encoderName, static_cast<ex::ExportQuality>(i));
            }
            int quality = static_cast<int>(s.quality);
            if (segmented("##export-quality", labels, quality, reasons)) {
                s.quality = static_cast<ex::ExportQuality>(quality);
                settingsChanged();
            }
            if (ex::qualityRowDisabledReason(s.videoCodec, encoderName) == nullptr && !encoderName.empty()) {
                alignControl();
                std::string const param = encoderShortName(encoderName) + " · "
                                        + ex::qualityParamLabel(encoderName, s.quality, s.transparentBackground);
                drawFittedHint(param);
            }
        }
        drawNormalizeNotes({ex::NormalizeChange::Quality});
    } else {
        mFormatTableOpen = false;
        rowLabel("playback.refactorEditor.export.format"_tr().c_str());
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(containerLabel(ex::ExportContainer::PngSequence).c_str());
    }

    rowLabel("playback.refactorEditor.export.resolution"_tr().c_str());
    bool const nativeSurface = ports::platformHost().traits().exportsAtNativeSurfaceSize;
    if (nativeSurface) {
        // DisplaySize is a label only. The settings stay 0×0 so the captured surface is not resized.
        int width  = 0;
        int height = 0;
        if (ImGui::GetCurrentContext() != nullptr) {
            ImVec2 const display = ImGui::GetIO().DisplaySize;
            width                = static_cast<int>(std::lround(display.x));
            height               = static_cast<int>(std::lround(display.y));
        }
        std::string const label = width > 0 && height > 0 ? "native resolution (" + std::to_string(width) + timesSign()
                                                                + std::to_string(height) + " of the screen)"
                                                          : "native resolution (screen size)";
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label.c_str());
        s.resolutionX     = 0;
        s.resolutionY     = 0;
        s.ssaa            = 1;
        mCustomResolution = false;
    } else {
        int preset = static_cast<int>(std::size(kResolutionPresets));
        for (int i = 0; i < static_cast<int>(std::size(kResolutionPresets)); ++i) {
            if (kResolutionPresets[i].width == s.resolutionX && kResolutionPresets[i].height == s.resolutionY)
                preset = i;
        }
        bool const        custom = preset == static_cast<int>(std::size(kResolutionPresets)) || mCustomResolution;
        std::string const preview =
            custom ? "playback.refactorEditor.export.custom"_tr() : std::string(kResolutionPresets[preset].label);
        if (widgets::beginCombo("##export-resolution", preview.c_str())) {
            for (int i = 0; i < static_cast<int>(std::size(kResolutionPresets)); ++i) {
                auto const&       item  = kResolutionPresets[i];
                std::string const label = std::string(item.label) + "  " + std::to_string(item.width) + " "
                                        + timesSign() + " " + std::to_string(item.height) + "##res" + std::to_string(i);
                if (ImGui::Selectable(label.c_str(), !custom && preset == i)) {
                    s.resolutionX     = item.width;
                    s.resolutionY     = item.height;
                    mCustomResolution = false;
                }
            }
            if (ImGui::Selectable(("playback.refactorEditor.export.custom"_tr() + "##res-custom").c_str(), custom)) {
                mCustomResolution = true;
            }
            widgets::endCombo();
        }
        if (custom) {
            alignControl();
            float const gap    = 4.0f * scale;
            float const xW     = ImGui::CalcTextSize(timesSign()).x;
            float const fieldW = std::floor((ImGui::GetContentRegionAvail().x - xW - gap * 2.0f) * 0.5f);
            ImGui::SetNextItemWidth(fieldW);
            clampedIntInput(
                "##export-width",
                s.resolutionX,
                kMinExportDimension,
                static_cast<int>(ex::MaxExportResolution)
            );
            ImGui::SameLine(0.0f, gap);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", timesSign());
            ImGui::SameLine(0.0f, gap);
            ImGui::SetNextItemWidth(-FLT_MIN);
            clampedIntInput(
                "##export-height",
                s.resolutionY,
                kMinExportDimension,
                static_cast<int>(ex::MaxExportResolution)
            );
        }
    }

    rowLabel("playback.refactorEditor.export.frameRate"_tr().c_str());
    {
        std::array const labels{
            std::string("30"),
            std::string("60"),
            std::string("120"),
            "playback.refactorEditor.export.custom"_tr()
        };
        std::array<char const*, 4> const noReasons{};
        segmented("##export-fps", labels, mState.fpsPreset, noReasons);
        if (mState.fpsPreset == static_cast<int>(std::size(kFpsPresets))) {
            alignControl();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::InputInt("##export-fps-custom", &mState.customFps, 0, 0)) {
                mState.customFps = std::clamp(mState.customFps, 1, kMaxExportFps);
            }
        }
    }

    if (!nativeSurface) {
        rowLabel("playback.refactorEditor.export.ssaa"_tr().c_str());
        {
            std::array const labels{
                std::string(kSsaaLabels[0]),
                std::string(kSsaaLabels[1]),
                std::string(kSsaaLabels[2])
            };
            std::array<char const*, 3> reasons{};
            int                        index = 0;
            for (std::size_t i = 0; i < reasons.size(); ++i) {
                if (!ex::supersampleFits(s.resolutionX, s.resolutionY, kSsaaFactors[i])) {
                    reasons[i] = "playback.refactorEditor.export.disabledSsaaTooLarge";
                }
                if (kSsaaFactors[i] == s.ssaa) index = static_cast<int>(i);
            }
            if (segmented("##export-ssaa", labels, index, reasons)) s.ssaa = kSsaaFactors[index];
            widgets::itemTooltip("playback.refactorEditor.export.ssaaHint"_tr().c_str());
        }
    }
    endCollapsibleCard();
}

void ExportPage::drawBackgroundCard(EditorFrameContext const& ctx) {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.cardBackground"_tr();
    if (!beginCollapsibleCard({"##export-background", title.c_str()}, mBackgroundOpen)) return;
    char const* const reason =
        ex::transparentDisabledReason(ex::queryTransparentBackground(s, ctx.state.capabilities.supportsSolidSky));
    bool transparent = s.transparentBackground;
    if (property::switchRow(
            "##export-transparent",
            "playback.refactorEditor.export.transparentBackground"_tr(),
            transparent,
            reason == nullptr,
            metrics::control()
        )) {
        s.transparentBackground = !transparent;
        settingsChanged();
    }
    if (reason) {
        widgets::itemTooltip(trKey(reason).c_str());
        drawWrappedHint(trKey(reason));
    }

    auto const& project  = *ctx.state.project;
    bool const  solidSky = project.skyMode == playback::state::editing::model::SkyMode::Solid;
    auto const  hexColor = [](uint32_t rgb) {
        std::array<char, 8> buf{};
        std::snprintf(buf.data(), buf.size(), "#%06X", static_cast<unsigned>(rgb & 0xFFFFFF));
        return std::string(buf.data());
    };
    std::string const skyValue =
        solidSky
            ? "playback.refactorEditor.export.backgroundSkySolid"_tr(hexColor(static_cast<uint32_t>(project.skyColor)))
            : "playback.refactorEditor.export.backgroundSkyVanilla"_tr();
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kTextDim);
    ImGui::TextUnformatted("playback.refactorEditor.export.backgroundSky"_tr(skyValue).c_str());
    ImGui::PopStyleColor();
    if (solidSky) {
        float const scale = metrics::scale();
        float const lineH = ImGui::GetTextLineHeight();
        float const size  = std::round(lineH * 0.75f);
        int const   rgb   = project.skyColor;
        ImGui::SameLine(0.0f, 6.0f * scale);
        ImVec2 const pos = ImGui::GetCursorScreenPos();
        ImVec2 const min{pos.x, pos.y + std::round((lineH - size) * 0.5f)};
        ImVec2 const max{min.x + size, min.y + size};
        auto* const  draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(min, max, IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 0xFF), 2.0f * scale);
        draw->AddRect(min, max, theme::kBorder, 2.0f * scale);
        ImGui::Dummy({size, lineH});
    }
    if (s.transparentBackground) {
        uint32_t const key = ex::transparentKeyColor(solidSky, static_cast<uint32_t>(project.skyColor));
        drawWrappedHint("playback.refactorEditor.export.backgroundKeyNote"_tr(hexColor(key)));
    }
    std::string const link = "playback.refactorEditor.export.backgroundEditInWorld"_tr();
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kAccent);
    ImGui::TextUnformatted(link.c_str());
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImVec2 const min = ImGui::GetItemRectMin();
        ImVec2 const max = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddLine({min.x, max.y}, max, theme::kAccent, 1.0f);
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) mWorldPageRequested = true;
    endCollapsibleCard();
}

void ExportPage::drawAudioCard(EditorFrameContext const& ctx) {
    auto const traits                = ports::platformHost().traits();
    bool const supportsVideo         = ctx.state.capabilities.ffmpegVideoExport && traits.supportsVideoEncoding;
    bool const supportsGameAudio     = traits.supportsGameAudioCapture;
    bool const supportsExternalAudio = traits.supportsExternalAudio;
    auto&      s                    = mState.settings;
    bool const timelapseTrackActive = keyframe::hasActiveTimelapseTrack(*ctx.state.project);
    bool const fixedTimelapse       = s.timelapse && !timelapseTrackActive;
    bool       gameAudio             = s.audio && !fixedTimelapse;
    if (!supportsVideo && !supportsGameAudio && !supportsExternalAudio && !gameAudio) return;

    bool const unavailable   = gameAudio && !supportsGameAudio;
    bool const externalAudio = supportsExternalAudio && s.externalAudio
                            && audio::external::hasPlayableExternalAudio(ctx.state.project->audioTracks);
    bool const muxes                = supportsVideo && ex::containerMuxesAudio(s.container);
    auto const codecIndex           = static_cast<std::size_t>(s.audioCodec);

    std::string const channels = s.audioStereo ? "playback.refactorEditor.export.audioStereo"_tr()
                                               : "playback.refactorEditor.export.audioMono"_tr();
    std::string       badge;
    if (unavailable) {
        badge = trKey("playback.refactorEditor.export.gameAudioUnavailableShort");
    } else if (!gameAudio && !externalAudio) {
        badge = "playback.refactorEditor.export.audioSummaryOff"_tr();
    } else if (!muxes) {
        badge = "WAV · " + channels;
    } else {
        badge = kAudioCodecLabels[std::min(codecIndex, std::size(kAudioCodecLabels) - 1)];
        if (ex::audioCodecUsesBitrate(s.audioCodec)) badge += " · " + std::to_string(s.audioBitrateKbps) + " kbps";
        badge += " · " + channels;
    }
    std::string const   title = "playback.refactorEditor.export.tabAudio"_tr();
    CollapsibleCardSpec spec{"##export-audio", title.c_str(), badge};
    spec.badgeCompact = badge.substr(0, badge.rfind(" · "));
    spec.switchValue   = &gameAudio;
    spec.switchEnabled = !fixedTimelapse && (supportsGameAudio || gameAudio);
    bool const open = beginCollapsibleCard(spec, mState.audioOpen);
    if (!fixedTimelapse && gameAudio != s.audio) s.audio = gameAudio;
    if (!open) return;

    if (unavailable) drawWrappedHint(trKey("playback.refactorEditor.export.gameAudioUnavailable"));
    else if (fixedTimelapse) drawWrappedHint("playback.refactorEditor.export.gameAudioDisabledTimelapseHint"_tr());
    if (!muxes) {
        drawWrappedHint(trKey("playback.refactorEditor.export.disabledAudioSidecar"));
    } else {
        rowLabel("playback.refactorEditor.export.audioCodec"_tr().c_str());
        std::array const           labels{std::string("AAC"), std::string("Opus"), std::string("FLAC")};
        std::array<char const*, 3> reasons{};
        for (std::size_t i = 0; i < reasons.size(); ++i) {
            reasons[i] = ex::audioCodecDisabledReason(s.container, kAudioCodecs[i]);
        }
        int codec = static_cast<int>(codecIndex);
        if (segmented("##export-audio-codec", labels, codec, reasons)) {
            s.audioCodec             = kAudioCodecs[codec];
            mState.codecChoice.audio = s.audioCodec;
            settingsChanged();
        }

        rowLabel("playback.refactorEditor.export.audioBitrate"_tr().c_str());
        std::array<std::string, 4> bitrateLabels;
        std::array<char const*, 4> bitrateReasons{};
        int                        bitrate = 1;
        for (std::size_t i = 0; i < bitrateLabels.size(); ++i) {
            bitrateLabels[i] = std::to_string(kAudioBitrates[i]) + "k";
            if (!ex::audioCodecUsesBitrate(s.audioCodec)) {
                bitrateReasons[i] = "playback.refactorEditor.export.disabledBitrateLossless";
            }
            if (kAudioBitrates[i] == s.audioBitrateKbps) bitrate = static_cast<int>(i);
        }
        if (segmented("##export-audio-bitrate", bitrateLabels, bitrate, bitrateReasons)) {
            s.audioBitrateKbps = kAudioBitrates[bitrate];
        }
    }

    rowLabel("playback.refactorEditor.export.audioChannels"_tr().c_str());
    {
        std::array const labels{
            "playback.refactorEditor.export.audioStereo"_tr(),
            "playback.refactorEditor.export.audioMono"_tr()
        };
        std::array<char const*, 2> const noReasons{};
        int                              mono = s.audioStereo ? 0 : 1;
        if (segmented("##export-audio-channels", labels, mono, noReasons)) s.audioStereo = mono == 0;
    }
    if (supportsExternalAudio) {
        ImGui::Checkbox("playback.refactorEditor.export.externalAudio"_tr().c_str(), &s.externalAudio);
        widgets::itemTooltip("playback.refactorEditor.export.externalAudioHint"_tr().c_str());
    }
    endCollapsibleCard();
}

void ExportPage::drawOutputCard() {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.output"_tr();
    if (!beginCollapsibleCard({"##export-output", title.c_str()}, mOutputOpen)) return;
    float const scale = metrics::scale();

    rowLabel("playback.refactorEditor.export.name"_tr().c_str());
    std::array<char, kExportNameBufferBytes> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "%s", mState.name.name.c_str());
    if (ImGui::InputTextWithHint("##export-name", mState.name.defaultName.c_str(), buffer.data(), buffer.size())) {
        mState.name.name = buffer.data();
        ex::noteNameEdited(mState.name);
    }
    if (!ImGui::IsItemActive()) {
        std::string const& shown = mState.name.name.empty() ? mState.name.defaultName : mState.name.name;
        if (ImGui::CalcTextSize(shown.c_str()).x > ImGui::GetItemRectSize().x - ImGui::GetStyle().FramePadding.x * 2.0f)
            widgets::itemTooltip(shown.c_str());
    }

    rowLabel("playback.refactorEditor.export.folder"_tr().c_str());
    bool const        supportsFilePicker = ports::platformHost().traits().supportsFilePicker;
    std::string const changeLabel        = "playback.refactorEditor.export.changeFolder"_tr();
    float const       buttonW = ImGui::CalcTextSize(changeLabel.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    float const       gap     = 4.0f * scale;
    bool const        stacked = supportsFilePicker && ImGui::GetContentRegionAvail().x < buttonW + gap + 80.0f * scale;
    std::string const folder  = pathUtf8(s.outputDirectory);
    float const       fieldW  = !supportsFilePicker || stacked ? ImGui::GetContentRegionAvail().x
                                                               : ImGui::GetContentRegionAvail().x - buttonW - gap;
    std::string       shown = ellipsizeMiddle(folder, std::max(1.0f, fieldW - ImGui::GetStyle().FramePadding.x * 2.0f));
    shown.resize(std::max<std::size_t>(shown.size() + 1, 2));
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputText("##export-folder", shown.data(), shown.size(), ImGuiInputTextFlags_ReadOnly);
    std::error_code ec;
    auto const      absolute = std::filesystem::absolute(s.outputDirectory, ec);
    widgets::itemTooltip((ec ? folder : pathUtf8(absolute.lexically_normal())).c_str());
    if (supportsFilePicker) {
        if (!stacked) ImGui::SameLine(0.0f, gap);
        else alignControl();
        pushButtonColors(false);
        if (ImGui::Button(
                (changeLabel + "##export-folder-pick").c_str(),
                {stacked ? -FLT_MIN : buttonW, metrics::control()}
            )) {
            playback::utils::requestPickFolder(
                s.outputDirectory,
                [pending = mPendingFolderPick](std::optional<std::filesystem::path> picked) {
                    if (!picked) return;
                    std::lock_guard lock(pending->mutex);
                    pending->path = std::move(*picked);
                }
            );
        }
        ImGui::PopStyleColor(4);
    }
    endCollapsibleCard();
}

void ExportPage::drawAdvancedCard(EditorFrameContext const& ctx) {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.tabAdvanced"_tr();
    if (!beginCollapsibleCard({"##export-advanced", title.c_str()}, mState.advancedOpen)) return;
    bool const supportsVideo =
        ctx.state.capabilities.ffmpegVideoExport && ports::platformHost().traits().supportsVideoEncoding;

    if (supportsVideo) {
        rowLabel("playback.refactorEditor.export.encodeSpeed"_tr().c_str());
        {
            std::array const labels{
                "playback.refactorEditor.export.encodeQuality"_tr(),
                "playback.refactorEditor.export.encodeFast"_tr(),
                "playback.refactorEditor.export.encodeFastest"_tr(),
            };
            std::array<char const*, 3> const noReasons{};
            int                              speed = static_cast<int>(s.encodeSpeed);
            if (segmented("##export-speed", labels, speed, noReasons))
                s.encodeSpeed = static_cast<ex::VideoEncodeSpeed>(speed);
            widgets::itemTooltip("playback.refactorEditor.export.encodeSpeedHint"_tr().c_str());
        }
    }
    rowLabel("playback.refactorEditor.export.warmupFrames"_tr().c_str());
    clampedIntInput("##export-warmup", s.warmupFrames, 0, kMaxWarmupFrames);
    widgets::itemTooltip("playback.refactorEditor.export.warmupHint"_tr().c_str());
    rowLabel("playback.refactorEditor.export.extraRenders"_tr().c_str());
    clampedIntInput("##export-extra-renders", s.extraRenders, 0, static_cast<int>(ex::MaxExportExtraRenders));
    widgets::itemTooltip("playback.refactorEditor.export.extraRendersHint"_tr().c_str());
    ImGui::Checkbox("playback.refactorEditor.export.hideHud"_tr().c_str(), &s.hideHud);
    widgets::itemTooltip("playback.refactorEditor.export.hideHudHint"_tr().c_str());

    bool const trackActive = keyframe::hasActiveTimelapseTrack(*ctx.state.project);
    ImGui::BeginDisabled(trackActive);
    ImGui::Checkbox("playback.refactorEditor.export.timelapse"_tr().c_str(), &s.timelapse);
    ImGui::EndDisabled();
    widgets::itemTooltip(
        trackActive ? "playback.refactorEditor.export.timelapseTrackOverrideHint"_tr().c_str()
                    : "playback.refactorEditor.export.timelapseHint"_tr().c_str()
    );
    if (s.timelapse && !trackActive) {
        rowLabel("playback.refactorEditor.export.timelapseInterval"_tr().c_str());
        std::array<std::string, std::size(kTimelapseLabels)>       labels;
        std::array<char const*, std::size(kTimelapseLabels)> const noReasons{};
        int                                                        interval = -1;
        for (std::size_t i = 0; i < labels.size(); ++i) {
            labels[i] = kTimelapseLabels[i];
            if (kTimelapseIntervals[i] == s.timelapseIntervalMs) interval = static_cast<int>(i);
        }
        if (segmented("##export-timelapse-interval", labels, interval, noReasons)) {
            s.timelapseIntervalMs =
                std::clamp(kTimelapseIntervals[interval], ex::MinTimelapseIntervalMs, ex::MaxTimelapseIntervalMs);
        }
        widgets::itemTooltip("playback.refactorEditor.export.timelapseIntervalHint"_tr().c_str());
    }
    endCollapsibleCard();
}

} // namespace playback::editor::ui

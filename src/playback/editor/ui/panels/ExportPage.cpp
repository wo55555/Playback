#include "ExportPage.h"

#include "ExportPageLayout.h"

#include "InspectorCards.h"
#include "playback/Playback.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportNormalize.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSummary.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/ShellUtils.h"

#include "imgui.h"
#include "ll/api/i18n/I18n.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace playback::editor::ui {

using namespace ll::i18n_literals;

namespace {

namespace ex = playback::exporting;

// The export range colour from the timeline, used only for the range line's mark and the range bar.
constexpr ImU32 kRangeGold = IM_COL32(0xe0, 0xb0, 0x40, 0xff);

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

constexpr ex::ExportContainer kContainers[] = {
    ex::ExportContainer::Mp4,
    ex::ExportContainer::Mkv,
    ex::ExportContainer::Mov,
    ex::ExportContainer::WebM,
    ex::ExportContainer::Gif,
    ex::ExportContainer::PngSequence,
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
};
constexpr ex::AudioCodec kAudioCodecs[]         = {ex::AudioCodec::Aac, ex::AudioCodec::Opus, ex::AudioCodec::Flac};
constexpr char const*    kAudioCodecLabels[]    = {"AAC", "Opus", "FLAC"};
constexpr uint32_t       kAudioBitrates[]       = {128, 192, 256, 320};
constexpr uint32_t       kTimelapseIntervals[]  = {50, 250, 1000, 5000, 60000};
constexpr char const*    kTimelapseLabels[]     = {"0.05s", "0.25s", "1s", "5s", "60s"};
constexpr uint32_t       kSsaaFactors[]         = {1, 2, 4};
constexpr char const*    kSsaaLabels[]          = {"1x", "2x", "4x"};
constexpr char const*    kExportLangPrefix      = "playback.refactorEditor.export.";
constexpr int            kMaxWarmupFrames       = 3600;
constexpr int            kMinExportDimension    = 16;
constexpr int            kMaxExportFps          = ex::MaxExportFps;
constexpr std::size_t    kExportNameBufferBytes = 128;

float gLabelWidth = 0.0f;

// Keys from the exporting layer are either full or relative to the export section.
std::string trKey(char const* key) {
    if (!key || *key == '\0') return {};
    std::string full = key;
    if (!full.starts_with("playback.")) full = kExportLangPrefix + full;
    return std::string(ll::i18n::getInstance().get(full, {}));
}

std::string pathUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return {reinterpret_cast<char const*>(u8.data()), u8.size()};
}

float controlHeight() { return std::round(28.0f * metrics::scale()); }

std::chrono::year_month_day today() {
    std::time_t const now = std::time(nullptr);
    std::tm           local{};
    localtime_s(&local, &now);
    return std::chrono::year_month_day{
        std::chrono::year{local.tm_year + 1900},
        std::chrono::month{static_cast<unsigned>(local.tm_mon + 1)},
        std::chrono::day{static_cast<unsigned>(local.tm_mday)}
    };
}

std::string containerLabel(ex::ExportContainer container) {
    switch (container) {
    case ex::ExportContainer::Mkv:
        return "MKV";
    case ex::ExportContainer::Mov:
        return "MOV";
    case ex::ExportContainer::WebM:
        return "WebM";
    case ex::ExportContainer::Gif:
        return "GIF";
    case ex::ExportContainer::PngSequence:
        return "playback.refactorEditor.export.pngSequence"_tr();
    case ex::ExportContainer::Mp4:
    default:
        return "MP4";
    }
}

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
    case ex::ExportEncoderBackend::MediaFoundation:
    default:
        return "Media Foundation";
    }
}

std::string shortDuration(double seconds) {
    if (seconds < 60.0) {
        return "playback.refactorEditor.export.durationSecondsShort"_tr(
            std::max(1, static_cast<int>(std::ceil(seconds)))
        );
    }
    return "playback.refactorEditor.export.durationMinutesShort"_tr(
        std::max(1, static_cast<int>(std::lround(seconds / 60.0)))
    );
}

// The short encoder name for the quality line: the hardware family, or the FFmpeg encoder without "lib".
std::string encoderShortName(std::string const& encoderName) {
    auto const backend = ex::backendOfEncoder(encoderName);
    if (backend != ex::ExportEncoderBackend::Software && backend != ex::ExportEncoderBackend::Auto) {
        return backendLabel(backend);
    }
    return encoderName.starts_with("lib") ? encoderName.substr(3) : encoderName;
}

// Window-local x of the current row's control column.
float gControlX = 0.0f;

// Window-local x where the current row starts.
float gRowStartX = 0.0f;

constexpr float kMinLabelColumn  = 56.0f;
constexpr float kMinControlWidth = 120.0f;
constexpr float kSegmentPad      = 8.0f;
constexpr float kCompactSegmentPad = 4.0f;

auto& getLogger() { return playback::Playback::getInstance().getSelf().getLogger(); }

[[nodiscard]] export_layout::RowLayout rowLayoutFor(float avail) {
    return export_layout::rowLayout(avail, gLabelWidth, kMinLabelColumn, kMinControlWidth);
}

float labelColumn(float avail) { return rowLayoutFor(avail).labelWidth; }

// Narrow panels put the label above the control instead.
bool rowStacks(float avail) { return rowLayoutFor(avail).stacked; }

// Moves a line below the control, such as a hint, into the control column.
void alignControl() {
    if (ImGui::GetCursorPosX() < gControlX) ImGui::SetCursorPosX(gControlX);
}

// The label column of a card row; the next item fills the control column.
void rowLabel(char const* label) {
    float const startX = ImGui::GetCursorPosX();
    auto const  row    = rowLayoutFor(ImGui::GetContentRegionAvail().x);
    gRowStartX         = startX;
    gControlX          = row.stacked ? startX : startX + row.labelWidth;
    ImGui::AlignTextToFramePadding();
    if (!row.stacked && ImGui::CalcTextSize(label).x > row.labelWidth - kSegmentPad) {
        // Too wide for the column: wrap inside it rather than stacking the row.
        ImGui::PushTextWrapPos(gControlX - kSegmentPad);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
    } else {
        ImGui::TextDisabled("%s", label);
    }
    if (!row.stacked) ImGui::SameLine(gControlX);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

// A label with a switch at the right end of the row. A disabled switch keeps its look at 40% opacity.
bool toggleRow(char const* id, std::string const& label, bool& value, bool enabled) {
    float const  scale  = metrics::scale();
    float const  h      = controlHeight();
    float const  width  = std::round(26.0f * scale);
    float const  height = std::round(14.0f * scale);
    ImVec2 const rowMin = ImGui::GetCursorScreenPos();
    float const  rowW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    ImGui::BeginDisabled(!enabled);
    bool const clicked = ImGui::InvisibleButton(id, {rowW, h}) && enabled;
    bool const hovered = enabled && ImGui::IsItemHovered();
    ImGui::EndDisabled();
    if (clicked) value = !value;
    int const   alpha = enabled ? 0xff : 0x66;
    auto* const dl    = ImGui::GetWindowDrawList();
    dl->AddText(
        {rowMin.x, std::round(rowMin.y + (h - ImGui::GetFontSize()) * 0.5f)},
        theme::withAlpha(theme::kText, alpha),
        label.c_str()
    );
    ImVec2 const switchMin{rowMin.x + rowW - width, std::round(rowMin.y + (h - height) * 0.5f)};
    ImVec2 const switchMax{switchMin.x + width, switchMin.y + height};
    ImU32 const  track = value ? theme::kAccent : (hovered ? theme::kButtonSubtleHover : theme::kButtonSubtle);
    dl->AddRectFilled(switchMin, switchMax, theme::withAlpha(track, alpha), height * 0.5f);
    dl->AddRect(switchMin, switchMax, theme::withAlpha(theme::kButtonSubtleBorder, alpha), height * 0.5f);
    float const knobX = value ? switchMax.x - height * 0.5f : switchMin.x + height * 0.5f;
    dl->AddCircleFilled(
        {knobX, switchMin.y + height * 0.5f},
        height * 0.5f - 2.0f * scale,
        theme::withAlpha(theme::kText, alpha)
    );
    return clicked;
}

void pushButtonColors(bool active) {
    ImGui::PushStyleColor(ImGuiCol_Button, active ? theme::kAccent : theme::kButtonSubtle);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active ? theme::kAccentHover : theme::kButtonSubtleHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active ? theme::kAccent : theme::kButtonSubtleActive);
    ImGui::PushStyleColor(ImGuiCol_Text, active ? theme::kIconHighlight : theme::kText);
}

// Equal segments that stack when a label would not fit. A non-null reason grays that segment and becomes its tooltip.
bool segmented(
    char const*                  id,
    std::span<std::string const> labels,
    int&                         index,
    std::span<char const* const> reasons,
    std::span<std::string const> shortLabels = {}
) {
    float const        gap   = 2.0f * metrics::scale();
    auto const         count = static_cast<int>(labels.size());
    std::vector<float> textWidths;
    for (auto const& label : labels) textWidths.push_back(ImGui::CalcTextSize(label.c_str()).x);
    auto widths =
        export_layout::segmentWidths(textWidths, kSegmentPad, gap, std::max(1.0f, ImGui::GetContentRegionAvail().x));
    if (widths.empty() && gControlX > gRowStartX && ImGui::GetCursorPosX() >= gControlX - 0.5f) {
        // No room beside the label: the segments take the full row under it.
        ImGui::NewLine();
        ImGui::SetCursorPosX(gRowStartX);
        gControlX = gRowStartX;
        widths    = export_layout::segmentWidths(
            textWidths,
            kSegmentPad,
            gap,
            std::max(1.0f, ImGui::GetContentRegionAvail().x)
        );
    }
    float       pad    = kSegmentPad;
    float const availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    if (widths.empty()) {
        // Tighter padding keeps a row of longer labels together before they stack.
        pad    = kCompactSegmentPad;
        widths = export_layout::segmentWidths(textWidths, pad, gap, availW);
    }
    std::span<std::string const> shown = labels;
    if (widths.empty() && shortLabels.size() == labels.size()) {
        // Short names, with the full ones in the tooltips, still beat a column of buttons.
        std::vector<float> shortWidths;
        for (auto const& label : shortLabels) shortWidths.push_back(ImGui::CalcTextSize(label.c_str()).x);
        pad    = kSegmentPad;
        widths = export_layout::segmentWidths(shortWidths, pad, gap, availW);
        if (widths.empty()) {
            pad    = kCompactSegmentPad;
            widths = export_layout::segmentWidths(shortWidths, pad, gap, availW);
        }
        if (!widths.empty()) shown = shortLabels;
    }
    if (static std::unordered_set<std::string> logged; logged.insert(id).second) {
        float need = gap * static_cast<float>(count - 1);
        for (float const w : textWidths) need += w + kSegmentPad;
        getLogger().debug(
            "Export page segments {}: available {:.1f}px, labels need {:.1f}px with {:.0f}px padding, {}",
            id,
            availW,
            need,
            kSegmentPad,
            widths.empty()                  ? "stacked"
            : shown.data() == labels.data() ? "one row"
                                            : "one row of short labels"
        );
    }
    bool const  stack   = widths.empty();
    float const startX  = ImGui::GetCursorPosX();
    bool        changed = false;
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {pad * 0.5f, ImGui::GetStyle().FramePadding.y});
    for (int i = 0; i < count; ++i) {
        if (i > 0 && !stack) ImGui::SameLine(0.0f, gap);
        else if (i > 0) ImGui::SetCursorPosX(startX);
        char const* const reason = i < static_cast<int>(reasons.size()) ? reasons[i] : nullptr;
        ImGui::PushID(i);
        pushButtonColors(i == index);
        ImGui::BeginDisabled(reason != nullptr);
        float const width = stack ? -FLT_MIN : widths[static_cast<std::size_t>(i)];
        if (ImGui::Button(shown[static_cast<std::size_t>(i)].c_str(), {width, controlHeight()}) && i != index) {
            index   = i;
            changed = true;
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor(4);
        bool const shortened = shown.data() != labels.data();
        if (reason) {
            std::string const why = trKey(reason);
            widgets::itemTooltip((shortened ? labels[i] + "\n" + why : why).c_str());
        } else if (shortened) {
            widgets::itemTooltip(labels[i].c_str());
        }
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return changed;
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

std::string batchName(std::string const& desired, std::unordered_set<std::string>& used) {
    std::string const base      = ex::sanitizeFileName(desired);
    std::string       candidate = base;
    for (int n = 2; !used.insert(candidate).second; ++n) candidate = base + " (" + std::to_string(n) + ")";
    return candidate;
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

// "×" when the font has it, otherwise a plain "x".
char const* timesSign() { return ImGui::GetFont()->IsGlyphInFont(0x00D7) ? "×" : "x"; }

// "1920×1080 · 60 FPS · H.264", the dim line next to a user preset's name.
std::string presetSummary(ex::ExportPreset const& preset) {
    int64_t const     den = std::max<int64_t>(1, preset.frameRate.denominator);
    long long const   fps = std::llround(static_cast<double>(preset.frameRate.numerator) / static_cast<double>(den));
    std::string const res = std::to_string(preset.resolutionX) + timesSign() + std::to_string(preset.resolutionY);
    return res + " · " + std::to_string(fps) + " FPS · " + std::string(ex::codecDisplayName(preset.videoCodec));
}

// 取消 and a primary button, right-aligned and stacked full width when they don't fit.
// Returns 1 for the primary button, -1 for 取消, 0 otherwise. `danger` draws the primary as red text.
int dialogButtons(
    std::string const& cancel,
    std::string const& primary,
    bool               primaryEnabled,
    char const*        disabledReason,
    bool               danger
) {
    float const scale    = metrics::scale();
    float const h        = controlHeight();
    float const gap      = 6.0f * scale;
    float const pad      = 14.0f * scale;
    float const cancelW  = ImGui::CalcTextSize(cancel.c_str()).x + pad * 2.0f;
    float const primaryW = ImGui::CalcTextSize(primary.c_str()).x + pad * 2.0f;
    float const avail    = ImGui::GetContentRegionAvail().x;
    bool const  stack    = cancelW + gap + primaryW > avail;
    if (!stack) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - cancelW - gap - primaryW);
    int result = 0;
    pushButtonColors(false);
    if (ImGui::Button(cancel.c_str(), {stack ? -FLT_MIN : cancelW, h})) result = -1;
    ImGui::PopStyleColor(4);
    if (!stack) ImGui::SameLine(0.0f, gap);
    pushButtonColors(!danger);
    if (danger) ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
    ImGui::BeginDisabled(!primaryEnabled);
    if (ImGui::Button(primary.c_str(), {stack ? -FLT_MIN : primaryW, h})) result = 1;
    ImGui::EndDisabled();
    ImGui::PopStyleColor(danger ? 5 : 4);
    if (!primaryEnabled && disabledReason) widgets::itemTooltip(trKey(disabledReason).c_str());
    return result;
}

} // namespace

void ExportPage::prepare(int totalTicks, bool ffmpegAvailable, int exportInTick, int exportOutTick) {
    ensureInitialized();
    totalTicks = std::max(0, totalTicks);
    bool const hasSceneRange =
        exportInTick >= 0 && exportOutTick > exportInTick && (exportInTick > 0 || exportOutTick < totalTicks);
    mState.settings.rangeMode = hasSceneRange ? ex::ExportRangeMode::SequenceInOut : ex::ExportRangeMode::EnabledClips;
    mState.sceneScope         = 0;
    mState.splitClips         = false;
    mState.singleClipId.clear();
    mState.selectedSceneIds.clear();
    mRangeOpen = true;
    if (!ffmpegAvailable && mState.settings.container != ex::ExportContainer::PngSequence) {
        mState.settings.container = ex::ExportContainer::PngSequence;
        settingsChanged();
    }
    ex::ensureExportResolution(mState.settings);
}

void ExportPage::ensureInitialized() {
    if (mInitialized) return;
    mInitialized      = true;
    mCaps             = ex::detectedEncoderCapabilities();
    auto changes      = ex::initializeExportPage(mState, mCaps);
    mCustomResolution = false;
    if (changes.empty()) {
        mState.normalizeNote.clear();
        return;
    }
    mState.normalizeNote.show(std::move(changes), mState.settings);
}

void ExportPage::presetSingleClip(std::string const& clipId) {
    mState.settings.rangeMode = ex::ExportRangeMode::SingleClip;
    mState.singleClipId       = clipId;
}

void ExportPage::presetScene(std::string const& sceneId, std::string const& activeSceneId, std::size_t sceneCount) {
    if (sceneCount > 1 && !sceneId.empty() && sceneId != activeSceneId) {
        mState.sceneScope         = 1;
        mState.settings.rangeMode = ex::ExportRangeMode::EnabledClips;
        mState.selectedSceneIds   = {sceneId};
    }
}

int ExportPage::fps() const {
    if (mState.fpsPreset >= 0 && mState.fpsPreset < static_cast<int>(std::size(kFpsPresets))) {
        return kFpsPresets[mState.fpsPreset];
    }
    return std::clamp(mState.customFps, 1, kMaxExportFps);
}

void ExportPage::settingsChanged() {
    auto changes = ex::normalizeSettings(mState.settings, mCaps ? &*mCaps : nullptr, &mState.codecChoice);
    if (changes.empty()) {
        mState.normalizeNote.clear();
        return;
    }
    mState.normalizeNote.show(std::move(changes), mState.settings);
}

void ExportPage::updateReadiness(PanelContext const& ctx) {
    auto const& state = ctx.state;
    if (!state.project) return;
    auto const& project = *state.project;
    auto&       s       = mState.settings;
    mCaps               = ex::detectedEncoderCapabilities();
    ensureInitialized();

    // Keep the choices in line with the project as it is now.
    auto const  orderedClips = state::editing::ClipOps::collectAllClipsWithCamera(project);
    auto const& scenes       = project.scenes;
    std::erase_if(mState.selectedSceneIds, [&](std::string const& id) {
        return std::ranges::none_of(scenes, [&](auto const& scene) { return scene.id == id; });
    });
    if (scenes.size() <= 1 || mState.selectedSceneIds.empty()) mState.sceneScope = 0;
    if (mState.sceneScope == 1) s.rangeMode = ex::ExportRangeMode::EnabledClips;
    bool const clipExists = std::ranges::any_of(orderedClips, [&](auto const& item) {
        return item.clip && item.clip->id == mState.singleClipId;
    });
    if (!clipExists) mState.singleClipId.clear();
    if (s.rangeMode == ex::ExportRangeMode::SingleClip && mState.singleClipId.empty() && !orderedClips.empty()
        && orderedClips.front().clip) {
        mState.singleClipId = orderedClips.front().clip->id;
    }
    int const  totalTicks = std::max(0, state.totalTicks);
    int const  inTick     = ctx.commands.exportStartTick();
    int const  outTick    = ctx.commands.exportEndTick();
    bool const hasRange   = inTick >= 0 && outTick > inTick && outTick <= totalTicks;
    s.startTick           = hasRange ? inTick : 0;
    s.endTick             = hasRange ? outTick : totalTicks;
    s.frameRate           = {fps(), 1};
    s.videoCrf.reset();
    if (!ex::supersampleFits(s.resolutionX, s.resolutionY, s.ssaa)) s.ssaa = 1;
    mState.normalizeNote.track(s);

    bool const timelapseTrackActive = keyframe::hasActiveTimelapseTrack(project);
    bool const fixedTimelapseActive = s.timelapse && !timelapseTrackActive;
    bool const hasExternalTracks    = !project.audioTracks.empty();

    // Default file name: world, date and the scene being exported.
    {
        std::string sceneLabel;
        auto const  labelFor = [&](std::string const& id) {
            for (std::size_t i = 0; i < scenes.size(); ++i) {
                if (scenes[i].id != id) continue;
                return ex::exportSceneLabel(scenes[i].name, "playback.refactorEditor.export.sceneFallback"_tr(i + 1));
            }
            return std::string{};
        };
        if (mState.sceneScope == 0) {
            auto const* active = state::editing::ClipOps::activeScene(project);
            sceneLabel         = labelFor(active ? active->id : project.activeSceneId);
        } else if (mState.selectedSceneIds.size() == 1) {
            sceneLabel = labelFor(mState.selectedSceneIds.front());
        }
        ex::applyDefaultName(mState.name, ex::buildDefaultExportName(state.activeReplayWorldName, today(), sceneLabel));
    }

    // The jobs the start button would queue, rebuilt every frame like the timeline they come from.
    ex::ExportSettings base = s;
    base.outputName         = ex::sanitizeFileName(ex::effectiveName(mState.name));
    base.timelapse          = fixedTimelapseActive;
    base.audio              = s.audio && !fixedTimelapseActive;
    base.selectedClipIds.clear();
    if (s.rangeMode == ex::ExportRangeMode::SingleClip && !mState.singleClipId.empty()) {
        base.selectedClipIds = {mState.singleClipId};
    }
    mJobs.clear();
    std::unordered_set<std::string> used;
    std::string const               stem = base.outputName;
    auto const addSplitJobs = [&](state::editing::model::Scene const& scene, bool withSceneName, bool single) {
        auto const sceneProject = state::editing::ClipOps::buildProjectForScene(project, scene);
        auto const slices       = state::editing::ClipOps::collectCompositedSlices(sceneProject, true);
        for (std::size_t i = 0; i < slices.size(); ++i) {
            auto const&       slice = slices[i];
            std::string const clipName =
                slice.clip ? slice.clip->name : "playback.refactorEditor.defaults.clip"_tr(i + 1);
            auto job      = base;
            job.rangeMode = ex::ExportRangeMode::SequenceInOut;
            job.startTick = slice.inTick;
            job.endTick   = slice.outTick;
            if (single && slices.size() == 1) job.outputName = batchName(stem, used);
            else if (withSceneName) job.outputName = batchName(stem + "_" + scene.name + "_" + clipName, used);
            else job.outputName = batchName(stem + "_" + clipName, used);
            mJobs.push_back({std::move(job), scene.id, withSceneName ? scene.name + " / " + clipName : clipName});
        }
    };
    if (mState.sceneScope == 1) {
        std::vector<state::editing::model::Scene const*> selected;
        for (auto const& scene : scenes) {
            if (std::ranges::find(mState.selectedSceneIds, scene.id) != mState.selectedSceneIds.end()) {
                selected.push_back(&scene);
            }
        }
        for (auto const* scene : selected) {
            if (mState.splitClips) {
                addSplitJobs(*scene, selected.size() > 1, selected.size() == 1);
                continue;
            }
            auto job       = base;
            job.rangeMode  = ex::ExportRangeMode::EnabledClips;
            job.outputName = batchName(selected.size() == 1 ? stem : stem + "_" + scene->name, used);
            mJobs.push_back({std::move(job), scene->id, scene->name});
        }
    } else {
        auto const*       active     = state::editing::ClipOps::activeScene(project);
        std::string const activeId   = active ? active->id : project.activeSceneId;
        std::string const activeName = active ? active->name : std::string{};
        if (s.rangeMode == ex::ExportRangeMode::EnabledClips && mState.splitClips && active) {
            addSplitJobs(*active, false, true);
        } else if (s.rangeMode == ex::ExportRangeMode::SequenceInOut && mState.splitClips && !orderedClips.empty()) {
            struct Overlap {
                std::string name;
                int         startTick;
                int         endTick;
            };
            auto const           slices = state::editing::ClipOps::collectCompositedSlices(project, true);
            std::vector<Overlap> overlapping;
            for (std::size_t i = 0; i < slices.size(); ++i) {
                int const start = std::max(slices[i].inTick, static_cast<int>(s.startTick));
                int const end   = std::min(slices[i].outTick, static_cast<int>(s.endTick));
                if (start >= end) continue;
                overlapping.push_back(
                    {slices[i].clip ? slices[i].clip->name : "playback.refactorEditor.defaults.clip"_tr(i + 1),
                     start,
                     end}
                );
            }
            for (auto const& item : overlapping) {
                auto job       = base;
                job.rangeMode  = ex::ExportRangeMode::SequenceInOut;
                job.startTick  = item.startTick;
                job.endTick    = item.endTick;
                job.outputName = batchName(overlapping.size() == 1 ? stem : stem + "_" + item.name, used);
                mJobs.push_back({std::move(job), activeId, item.name});
            }
            if (overlapping.empty()) mJobs.push_back({base, activeId, activeName});
        } else {
            auto job       = base;
            job.outputName = batchName(stem, used);
            mJobs.push_back({std::move(job), activeId, activeName});
        }
    }

    // Compiling copies the project per scene, so it only runs again after an edit or a settings change.
    bool const sameProject = !mCompiledProject.expired() && !mCompiledProject.owner_before(state.project)
                          && !state.project.owner_before(mCompiledProject);
    bool const sameJobs = std::ranges::equal(mJobs, mCompiledJobs, [](auto const& a, auto const& b) {
        return a.sceneId == b.sceneId && a.settings == b.settings;
    });
    if (!sameProject || !sameJobs) {
        mCompiledProject = state.project;
        mCompiledJobs    = mJobs;
        mFrameCount      = 0;
        mTimelineValid   = !mJobs.empty();
        for (auto const& job : mJobs) {
            auto const* scene    = state::editing::ClipOps::findScene(project, job.sceneId);
            auto const  compiled = scene ? ex::ExportPlanCompiler::compile(
                                              job.settings,
                                              state::editing::ClipOps::buildProjectForScene(project, *scene)
                                          )
                                         : ex::ExportPlanCompiler::compile(job.settings, project);
            if (!compiled) {
                mTimelineValid = false;
                break;
            }
            mFrameCount += compiled.plan->frameCount;
        }
    }

    mReadiness = ex::exportReadiness(
        base,
        mCaps,
        hasExternalTracks,
        mCaps ? trKey(ex::summarySoftwareLangKey()) : "playback.refactorEditor.export.encoderDetectingShort"_tr(),
        ex::queryTransparentBackground(base)
    );
    if (mReadiness.ready) {
        bool const formatAvailable =
            s.container == ex::ExportContainer::PngSequence || state.capabilities.ffmpegVideoExport;
        bool const validCapture = s.resolutionX >= kMinExportDimension && s.resolutionY >= kMinExportDimension
                               && ex::supersampleFits(s.resolutionX, s.resolutionY, s.ssaa)
                               && s.warmupFrames <= static_cast<uint32_t>(kMaxWarmupFrames)
                               && s.extraRenders <= ex::MaxExportExtraRenders;
        char const* problem = nullptr;
        if (!state.capabilities.videoExport || !formatAvailable) {
            problem = "playback.refactorEditor.export.ffmpegUnavailable";
        } else if (!mTimelineValid) {
            problem = "playback.refactorEditor.export.invalidTimeline";
        } else if (!validCapture) {
            problem = "playback.refactorEditor.export.invalidCapture";
        } else if (s.outputDirectory.empty()) {
            problem = "playback.refactorEditor.export.invalidOutput";
        }
        if (problem) {
            mReadiness.ready        = false;
            mReadiness.issueLangKey = problem;
        }
    }
}

void ExportPage::draw(PanelContext const& ctx) {
    auto const& state = ctx.state;
    if (!state.project) return;
    auto const& project = *state.project;
    auto&       s       = mState.settings;
    // Back after another page or an export (whose progress screen replaces the editor, so this page is not drawn):
    // restore the cards' scroll and drop the note about the last change.
    bool const exportActive = ex::isExportActive(state.exportStatus.state);
    bool const resumed      = mResume.update(
        ImGui::GetFrameCount(),
        std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(),
        static_cast<int>(state.exportStatus.state),
        std::filesystem::hash_value(state.exportStatus.outputPath)
    );
    if (exportActive) mCardsScroll.hold();
    if (resumed) {
        mState.normalizeNote.clear();
        if (!exportActive) {
            bool const restoring = mCardsScroll.arm();
            mLogScrollRestore    = mResume.afterExport && restoring;
            if (mResume.afterExport && !restoring) {
                getLogger().info("Export page cards scroll after the export: nothing to restore");
            }
        }
    }
    updateReadiness(ctx);

    // Layout: the cards scroll, the footer stays pinned under them.
    float const scale = metrics::scale();
    ImGui::PushStyleVar(
        ImGuiStyleVar_FramePadding,
        {6.0f * scale, std::max(0.0f, (controlHeight() - ImGui::GetFontSize()) * 0.5f)}
    );
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
    gLabelWidth = 0.0f;
    for (char const* key :
         {"playback.refactorEditor.export.format",
          "playback.refactorEditor.export.videoCodec",
          "playback.refactorEditor.export.encoder",
          "playback.refactorEditor.export.quality",
          "playback.refactorEditor.export.resolution",
          "playback.refactorEditor.export.frameRate",
          "playback.refactorEditor.export.ssaa",
          "playback.refactorEditor.export.name",
          "playback.refactorEditor.export.folder",
          "playback.refactorEditor.export.startTick",
          "playback.refactorEditor.export.endTick",
          "playback.refactorEditor.export.presetBuiltInLabel",
          "playback.refactorEditor.export.audioCodec",
          "playback.refactorEditor.export.audioBitrate",
          "playback.refactorEditor.export.audioChannels"}) {
        gLabelWidth = std::max(gLabelWidth, ImGui::CalcTextSize(trKey(key).c_str()).x);
    }
    // The format label carries the "?" button.
    gLabelWidth = std::max(
        gLabelWidth,
        ImGui::CalcTextSize("playback.refactorEditor.export.format"_tr().c_str()).x + 4.0f * scale + controlHeight()
    );

    float const panelLeft = ImGui::GetWindowPos().x - metrics::rail();
    float const footerH   = mFooterHeight > 0.0f ? mFooterHeight : 110.0f * scale;
    float const cardsH    = std::max(80.0f * scale, ImGui::GetContentRegionAvail().y - footerH);
    // The footer stays put, so the inspector body never scrolls on this page. The cards area takes the wheel itself:
    // the cards are child windows of their own and the wheel has to reach it from any of them.
    ImGui::SetScrollY(0.0f);
    ImGui::BeginChild("##ExportCards", {0.0f, cardsH}, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse);
    if (auto const target = mCardsScroll.frame(ImGui::GetScrollY(), ImGui::GetScrollMaxY())) {
        ImGui::SetScrollY(*target);
    }
    if (auto const outcome = std::exchange(mCardsScroll.outcome, std::nullopt); outcome && mLogScrollRestore) {
        mLogScrollRestore = false;
        getLogger().info(
            "Export page cards scroll after the export: {} {:.0f}px, now {:.0f}px of {:.0f}px ({} tries, {} short "
            "frames)",
            outcome->restored ? "restored" : "gave up on",
            outcome->wanted,
            outcome->scroll,
            outcome->scrollMax,
            outcome->attempts,
            outcome->waited
        );
    }
    property::InspectorHeaderOptions headerOpts{};
    property::beginInspector("playback.refactorEditor.inspector.export"_tr(), mReadiness.summary, headerOpts);
    drawPresetsCard();
    drawRangeCard(ctx);
    drawVideoCard(ctx);
    drawBackgroundCard(ctx);
    drawAudioCard(ctx);
    drawOutputCard();
    drawAdvancedCard(ctx);
    drawPresetPopups();
    if (float const wheel = ImGui::GetIO().MouseWheel;
        wheel != 0.0f && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
        float const step = std::min(ImGui::GetFontSize() * 5.0f, ImGui::GetWindowHeight() * 0.67f);
        mCardsScroll.cancel();
        ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() - wheel * step, 0.0f, ImGui::GetScrollMaxY()));
    }
    ImGui::EndChild();

    float const footerTop = ImGui::GetCursorPosY();
    drawFooter(ctx);
    mFooterHeight = ImGui::GetCursorPosY() - footerTop;
    drawFormatTable(mInspectorLeft > 0.0f ? mInspectorLeft : panelLeft);
    ImGui::PopStyleVar(3);
}

void ExportPage::selectPreset(ex::ExportPreset const& preset) {
    ex::ExportPreset const copy    = preset;
    auto changes = ex::selectExportPreset(mState, copy, mCaps, ex::queryTransparentBackground(mState.settings));
    mCustomResolution              = false;
    if (changes.empty()) {
        mState.normalizeNote.clear();
        return;
    }
    mState.normalizeNote.show(std::move(changes), mState.settings);
}

void ExportPage::openPresetDialog(PresetDialog dialog, std::string targetId, std::string const& name) {
    std::size_t length = std::min(name.size(), mPresetNameBuffer.size() - 1);
    // Never cut a UTF-8 sequence in half.
    while (length > 0 && length < name.size() && (static_cast<unsigned char>(name[length]) & 0xc0) == 0x80) --length;
    std::fill(mPresetNameBuffer.begin(), mPresetNameBuffer.end(), '\0');
    std::copy_n(name.data(), length, mPresetNameBuffer.data());
    mPresetDialog        = dialog;
    mPresetTargetId      = std::move(targetId);
    mPresetDialogPending = true;
    mFormatTableOpen     = false;
}

void ExportPage::savePresetStore() {
    auto& store = ex::userExportPresets();
    bool  saved = false;
    try {
        saved = store.save();
    } catch (std::exception const&) {
        saved = false;
    }
    mPresetStoreError =
        saved ? std::string{} : "playback.refactorEditor.export.presetSaveFailed"_tr(pathUtf8(store.path()));
}

void ExportPage::drawPresetsCard() {
    auto&               store  = ex::userExportPresets();
    float const         scale  = metrics::scale();
    std::string const   title  = "playback.refactorEditor.export.cardPresets"_tr();
    std::string const   action = "playback.refactorEditor.export.presetSaveAs"_tr();
    CollapsibleCardSpec spec{"##export-presets", title.c_str()};
    if (ex::presetModified(mState)) spec.badge = "playback.refactorEditor.export.presetModified"_tr();
    spec.actionLabel       = action.c_str();
    bool       saveClicked = false;
    bool const open        = beginCollapsibleCard(spec, mPresetsOpen, &saveClicked);
    if (saveClicked) {
        openPresetDialog(
            PresetDialog::Save,
            {},
            store.uniqueName("playback.refactorEditor.export.presetDefaultName"_tr())
        );
    }
    if (!open) return;

    std::string const selectedId = mState.preset ? mState.preset->id : std::string{};
    auto*             drawList   = ImGui::GetWindowDrawList();

    // Built-ins: chips with a dim lock, wrapping like the scene chips.
    // The chips use the whole card width so several fit on a line in a narrow inspector.
    ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetBuiltInLabel"_tr().c_str());
    {
        constexpr float          chipPad = 4.0f;
        float const              lockGap = metrics::iconTextGap();
        float const              gap     = std::round(3.0f * scale);
        float const              availW  = ImGui::GetContentRegionAvail().x;
        float const              lockW   = ImGui::CalcTextSize(ICON_LOCK).x;
        std::string const        locked  = "playback.refactorEditor.export.presetBuiltInLocked"_tr();
        auto const&              presets = ex::builtInExportPresets();
        std::vector<std::string> names;
        std::vector<float>       widths;
        for (auto const& preset : presets) {
            names.push_back(trKey(preset.name.c_str()));
            widths.push_back(
                std::min(availW, chipPad * 2.0f + lockW + lockGap + ImGui::CalcTextSize(names.back().c_str()).x)
            );
        }
        auto const lines = export_layout::flowLines(widths, gap, availW);
        for (std::size_t i = 0; i < presets.size(); ++i) {
            auto const&        preset = presets[i];
            std::string const& name   = names[i];
            float const        w      = widths[i];
            if (i > 0 && lines[i] == lines[i - 1]) ImGui::SameLine(0.0f, gap);
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {1.0f, 0.5f});
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {chipPad, ImGui::GetStyle().FramePadding.y});
            bool const clicked = property::choiceChip((name + "##" + preset.id).c_str(), preset.id == selectedId, w);
            ImGui::PopStyleVar(2);
            ImVec2 const min = ImGui::GetItemRectMin();
            ImVec2 const max = ImGui::GetItemRectMax();
            drawList->AddText(
                {min.x + chipPad, std::round((min.y + max.y - ImGui::GetFontSize()) * 0.5f)},
                theme::kTextDim,
                ICON_LOCK
            );
            widgets::itemTooltip(locked.c_str());
            if (clicked) selectPreset(preset);
        }
    }

    // The user's presets: a row each, with a ⋯ menu.
    ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetMine"_tr().c_str());
    auto const& presets = store.presets();
    if (presets.empty()) drawWrappedHint("playback.refactorEditor.export.presetMineEmpty"_tr());
    std::optional<ex::ExportPreset> picked;
    float const                     rowH    = controlHeight();
    float const                     btnW    = metrics::iconButton();
    std::string const               moreTip = "playback.refactorEditor.export.presetMore"_tr();
    for (auto const& preset : presets) {
        ImGui::PushID(preset.id.c_str());
        float const  rowW = ImGui::GetContentRegionAvail().x;
        float const  selW = std::max(1.0f, rowW - btnW - 4.0f * scale);
        ImVec2 const pos  = ImGui::GetCursorScreenPos();
        float const  rowY = ImGui::GetCursorPosY();
        if (ImGui::Selectable("##preset-row", preset.id == selectedId, ImGuiSelectableFlags_None, {selW, rowH})) {
            picked = preset;
        }
        float const       textY    = std::round(pos.y + (rowH - ImGui::GetFontSize()) * 0.5f);
        float const       nameW    = ImGui::CalcTextSize(preset.name.c_str()).x;
        float const       summaryX = pos.x + 6.0f * scale + std::max(nameW + 14.0f * scale, 96.0f * scale);
        std::string const summary  = presetSummary(preset);
        std::string const shown    = ellipsizeEnd(summary, std::max(0.0f, pos.x + selW - 4.0f * scale - summaryX));
        if (shown != summary) widgets::itemTooltip((preset.name + "\n" + summary).c_str());
        drawList->PushClipRect(pos, {pos.x + selW - 4.0f * scale, pos.y + rowH}, true);
        drawList->AddText({pos.x + 6.0f * scale, textY}, theme::kText, preset.name.c_str());
        drawList->AddText({summaryX, textY}, theme::kTextDim, shown.c_str());
        drawList->PopClipRect();
        ImGui::SameLine(0.0f, 4.0f * scale);
        ImGui::SetCursorPosY(rowY + std::max(0.0f, (rowH - btnW) * 0.5f));
        if (widgets::iconToggle(
                "##preset-more",
                ICON_MORE,
                moreTip.c_str(),
                mPresetMenuVisible && mPresetTargetId == preset.id
            )) {
            mPresetTargetId    = preset.id;
            mPresetMenuMin     = ImGui::GetItemRectMin();
            mPresetMenuMax     = ImGui::GetItemRectMax();
            mPresetMenuPending = true;
            mFormatTableOpen   = false;
        }
        // Pad with an item: moving the cursor past the last item would extend the card without one.
        float const rowEnd = rowY + rowH + ImGui::GetStyle().ItemSpacing.y;
        if (ImGui::GetCursorPosY() < rowEnd) {
            ImGui::Dummy({0.0f, std::max(0.0f, rowEnd - ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y)});
        }
        ImGui::PopID();
    }
    if (picked) selectPreset(*picked);

    if (mState.preset && !ex::presetModified(mState)) {
        for (char const* note : mState.preset->notes) drawWrappedHint(trKey(note));
    }
    if (!mPresetStoreError.empty()) drawWrappedHint(mPresetStoreError);
    endCollapsibleCard();
}

void ExportPage::drawPresetPopups() {
    auto&             store         = ex::userExportPresets();
    float const       scale         = metrics::scale();
    std::string const renameLabel   = "playback.refactorEditor.export.presetRename"_tr();
    std::string const overwriteText = "playback.refactorEditor.export.presetOverwrite"_tr();
    std::string const deleteLabel   = "playback.refactorEditor.export.presetDelete"_tr();
    std::string const cancelLabel   = "playback.refactorEditor.export.presetCancel"_tr();

    // The ⋯ menu opens under its button, right edges aligned.
    float menuW = 0.0f;
    for (auto const* label : {&renameLabel, &overwriteText, &deleteLabel}) {
        menuW = std::max(menuW, ImGui::CalcTextSize(label->c_str()).x);
    }
    menuW += 40.0f * scale;
    if (mPresetMenuPending) {
        mPresetMenuPending = false;
        widgets::openAnchoredPopup("##preset-menu", {mPresetMenuMax.x - menuW, mPresetMenuMin.y}, mPresetMenuMax);
    }
    mPresetMenuVisible = false;
    if (widgets::beginAnchoredPopup("##preset-menu", menuW)) {
        mPresetMenuVisible = true;
        if (auto const* target = store.find(mPresetTargetId); !target) {
            ImGui::CloseCurrentPopup();
        } else {
            std::string const name = target->name;
            if (ImGui::Selectable(renameLabel.c_str())) openPresetDialog(PresetDialog::Rename, mPresetTargetId, name);
            if (ImGui::Selectable(overwriteText.c_str())
                && store.overwrite(mPresetTargetId, ex::capturePreset(mState.settings, name))) {
                ex::rebaselinePreset(mState, mPresetTargetId);
                savePresetStore();
            }
            ImGui::Separator();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
            if (ImGui::Selectable(deleteLabel.c_str())) openPresetDialog(PresetDialog::Delete, mPresetTargetId, name);
            ImGui::PopStyleColor();
        }
        widgets::endAnchoredPopup();
    }

    if (mPresetDialogPending) {
        mPresetDialogPending = false;
        ImGui::OpenPopup("##preset-dialog");
    }
    if (mPresetDialog == PresetDialog::None) return;
    float const width = 320.0f * scale;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
    ImGui::SetNextWindowSizeConstraints({width, 0.0f}, {width, FLT_MAX});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {14.0f * scale, 12.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * scale);
    bool const open = ImGui::BeginPopupModal(
        "##preset-dialog",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings
    );
    ImGui::PopStyleVar(2);
    if (!open) {
        mPresetDialog = PresetDialog::None;
        return;
    }

    auto const* target = mPresetDialog == PresetDialog::Save ? nullptr : store.find(mPresetTargetId);
    bool        close  = mPresetDialog != PresetDialog::Save && !target;
    if (!close && mPresetDialog == PresetDialog::Delete) {
        ImGui::TextUnformatted("playback.refactorEditor.export.presetDeleteTitle"_tr().c_str());
        ImGui::Dummy({0.0f, 4.0f * scale});
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetDeleteConfirm"_tr(target->name).c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy({0.0f, 8.0f * scale});
        int const choice = dialogButtons(cancelLabel, deleteLabel, true, nullptr, true);
        if (choice == 1) {
            std::string const id = mPresetTargetId;
            store.remove(id);
            if (mState.preset && mState.preset->id == id) mState.preset.reset();
            savePresetStore();
        }
        close = choice != 0;
    } else if (!close) {
        bool const saving = mPresetDialog == PresetDialog::Save;
        ImGui::TextUnformatted((saving ? "playback.refactorEditor.export.presetSaveTitle"_tr()
                                       : "playback.refactorEditor.export.presetRenameTitle"_tr())
                                   .c_str());
        ImGui::Dummy({0.0f, 4.0f * scale});
        ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetNameLabel"_tr().c_str());
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-FLT_MIN);
        bool const entered = ImGui::InputTextWithHint(
            "##preset-name",
            "playback.refactorEditor.export.presetNamePlaceholder"_tr().c_str(),
            mPresetNameBuffer.data(),
            mPresetNameBuffer.size(),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
        );
        std::string const name  = ex::trimmedPresetName(mPresetNameBuffer.data());
        bool const        valid = !name.empty();
        if (valid && !(target && target->name == name)) {
            if (std::string const unique = store.uniqueName(name); unique != name) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetNameTaken"_tr(unique).c_str());
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::Dummy({0.0f, 8.0f * scale});
        int choice = dialogButtons(
            cancelLabel,
            "playback.refactorEditor.export.presetSave"_tr(),
            valid,
            "playback.refactorEditor.export.presetNameEmpty",
            false
        );
        if (entered && valid) choice = 1;
        if (choice == 1) {
            if (saving) {
                std::string const id = store.add(ex::capturePreset(mState.settings, name)).id;
                ex::rebaselinePreset(mState, id);
            } else {
                store.rename(mPresetTargetId, name);
            }
            savePresetStore();
        }
        close = choice != 0;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        close = true;
        widgets::consumeEscape();
    }
    if (close) {
        ImGui::CloseCurrentPopup();
        mPresetDialog = PresetDialog::None;
    }
    ImGui::EndPopup();
}

void ExportPage::drawRangeCard(PanelContext const& ctx) {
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
            ctx.commands.seekTo(start);
        }
        widgets::itemTooltip("playback.refactorEditor.timeline.jumpToInPoint"_tr().c_str());
        ImGui::SameLine(0.0f, gap);
        if (property::choiceChip(
                ("playback.refactorEditor.export.endRangeChip"_tr(widgets::formatTick(end)) + "##export-out").c_str(),
                state.currentTick == end,
                -1.0f,
                theme::kTextDim
            )) {
            ctx.commands.seekTo(end);
        }
        widgets::itemTooltip("playback.refactorEditor.timeline.jumpToOutPoint"_tr().c_str());

        // Typed ticks apply as they are entered; an in point past the out point moves the out point to the end,
        // like marking the in point on the timeline does.
        std::string const usePlayhead = "playback.refactorEditor.export.usePlayhead"_tr();
        std::string const jumpToFrame = "playback.refactorEditor.export.jumpToFrame"_tr();
        auto const        tickRow     = [&](char const* labelKey, char const* id, bool isIn) {
            rowLabel(trKey(labelKey).c_str());
            float const btnW = metrics::iconButton();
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
                    ctx.commands.setExportRange(range->in, range->out);
                }
            }
            ImGui::SameLine(0.0f, gap);
            if (widgets::iconButton("##use-playhead", ICON_CLOCK, usePlayhead.c_str())) {
                ctx.commands.markExportPoint(isIn);
            }
            ImGui::SameLine(0.0f, gap);
            if (widgets::iconButton("##jump", ICON_EYE, jumpToFrame.c_str())) ctx.commands.seekTo(isIn ? start : end);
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
        ImGui::TextDisabled("%s", line.c_str());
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
            ctx.commands.seekTo(*seekTick);
        }
        if (!stack) {
            ImGui::SameLine(0.0f, gap);
            ImGui::SetCursorPosY(rowY + std::max(0.0f, (ImGui::GetFrameHeight() - chipH) * 0.5f));
        }
        ImGui::BeginDisabled(isFull);
        if (property::choiceChip((full + "##export-full-range").c_str(), false, stack ? -1.0f : chipW)) {
            ctx.commands.clearExportRange();
        }
        ImGui::EndDisabled();
        if (isFull) widgets::itemTooltip("playback.refactorEditor.export.fullRangeActive"_tr().c_str());
    }
    endCollapsibleCard();
}

void ExportPage::drawVideoCard(PanelContext const& ctx) {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.tabVideo"_tr();
    if (!beginCollapsibleCard({"##export-video", title.c_str()}, mVideoOpen)) return;
    bool const  ffmpeg = ctx.state.capabilities.ffmpegVideoExport;
    float const scale  = metrics::scale();
    float const h      = controlHeight();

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
        if (!mFormatTableOpen) widgets::itemTooltip("playback.refactorEditor.export.formatTableButton"_tr().c_str());
        gControlX = stacked ? startX : startX + labelColumn(avail);
        if (!stacked) ImGui::SameLine(gControlX);
        ImGui::SetNextItemWidth(-FLT_MIN);
    }
    if (reasonCombo<ex::ExportContainer>(
            "##export-container",
            kContainers,
            s.container,
            containerLabel,
            [&](ex::ExportContainer container) -> char const* {
                return !ffmpeg && container != ex::ExportContainer::PngSequence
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
        {ex::NormalizeChange::VideoCodec, ex::NormalizeChange::AudioCodec, ex::NormalizeChange::TransparentBackground}
    );

    rowLabel("playback.refactorEditor.export.encoder"_tr().c_str());
    if (reasonCombo<ex::ExportEncoderBackend>(
            "##export-encoder",
            kBackends,
            s.encoder,
            backendLabel,
            [&](ex::ExportEncoderBackend backend) { return ex::backendDisabledReason(s.videoCodec, backend, mCaps); }
        )) {
        mState.codecChoice.encoder = s.encoder;
        settingsChanged();
    }
    drawNormalizeNotes({ex::NormalizeChange::Backend});
    alignControl();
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
        // The card keeps its own padding clear on the right, as beginCard insets its content.
        if (ImGui::CalcTextSize(full.c_str()).x <= ImGui::GetContentRegionAvail().x - 8.0f * metrics::scale()) {
            ImGui::TextDisabled("%s", full.c_str());
        } else {
            ImGui::TextDisabled(
                "%s",
                "playback.refactorEditor.export.encoderDetectedCount"_tr(std::to_string(count)).c_str()
            );
            widgets::itemTooltip(names.c_str());
        }
    } else if (std::ranges::any_of(kCodecs, [&](ex::ExportVideoCodec codec) {
                   return std::ranges::any_of(
                       ex::availableBackends(codec, *mCaps),
                       [](ex::ExportEncoderBackend backend) { return backend != ex::ExportEncoderBackend::Software; }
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
            ImGui::TextDisabled("%s", param.c_str());
        }
    }
    drawNormalizeNotes({ex::NormalizeChange::Quality});

    rowLabel("playback.refactorEditor.export.resolution"_tr().c_str());
    {
        int preset = static_cast<int>(std::size(kResolutionPresets));
        for (int i = 0; i < static_cast<int>(std::size(kResolutionPresets)); ++i) {
            if (kResolutionPresets[i].width == s.resolutionX && kResolutionPresets[i].height == s.resolutionY)
                preset = i;
        }
        bool const        custom  = preset == static_cast<int>(std::size(kResolutionPresets)) || mCustomResolution;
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

    rowLabel("playback.refactorEditor.export.ssaa"_tr().c_str());
    {
        std::array const labels{std::string(kSsaaLabels[0]), std::string(kSsaaLabels[1]), std::string(kSsaaLabels[2])};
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
    endCollapsibleCard();
}

void ExportPage::drawBackgroundCard(PanelContext const& ctx) {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.cardBackground"_tr();
    if (!beginCollapsibleCard({"##export-background", title.c_str()}, mBackgroundOpen)) return;
    char const* const reason      = ex::transparentDisabledReason(ex::queryTransparentBackground(s));
    bool              transparent = s.transparentBackground;
    if (toggleRow(
            "##export-transparent",
            "playback.refactorEditor.export.transparentBackground"_tr(),
            transparent,
            reason == nullptr
        )) {
        s.transparentBackground = transparent;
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

void ExportPage::drawAudioCard(PanelContext const& ctx) {
    auto&      s                    = mState.settings;
    bool const timelapseTrackActive = keyframe::hasActiveTimelapseTrack(*ctx.state.project);
    bool const fixedTimelapse       = s.timelapse && !timelapseTrackActive;
    bool const muxes                = ex::containerMuxesAudio(s.container);
    auto const codecIndex           = static_cast<std::size_t>(s.audioCodec);

    std::string const channels = s.audioStereo ? "playback.refactorEditor.export.audioStereo"_tr()
                                               : "playback.refactorEditor.export.audioMono"_tr();
    std::string       badge;
    if (!s.audio && !s.externalAudio) {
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
    spec.badgeCompact  = badge.substr(0, badge.rfind(" · "));
    bool gameAudio     = s.audio && !fixedTimelapse;
    spec.switchValue   = &gameAudio;
    spec.switchEnabled = !fixedTimelapse;
    bool const open    = beginCollapsibleCard(spec, mState.audioOpen);
    if (!fixedTimelapse && gameAudio != s.audio) s.audio = gameAudio;
    if (!open) return;

    if (fixedTimelapse) drawWrappedHint("playback.refactorEditor.export.gameAudioDisabledTimelapseHint"_tr());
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
    ImGui::Checkbox("playback.refactorEditor.export.externalAudio"_tr().c_str(), &s.externalAudio);
    widgets::itemTooltip("playback.refactorEditor.export.externalAudioHint"_tr().c_str());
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
    std::string const changeLabel = "playback.refactorEditor.export.changeFolder"_tr();
    float const       buttonW = ImGui::CalcTextSize(changeLabel.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    float const       gap     = 4.0f * scale;
    bool const        stacked = ImGui::GetContentRegionAvail().x < buttonW + gap + 80.0f * scale;
    std::string const folder  = pathUtf8(s.outputDirectory);
    float const fieldW = stacked ? ImGui::GetContentRegionAvail().x : ImGui::GetContentRegionAvail().x - buttonW - gap;
    std::string shown  = ellipsizeMiddle(folder, std::max(1.0f, fieldW - ImGui::GetStyle().FramePadding.x * 2.0f));
    shown.resize(std::max<std::size_t>(shown.size() + 1, 2));
    ImGui::SetNextItemWidth(fieldW);
    ImGui::InputText("##export-folder", shown.data(), shown.size(), ImGuiInputTextFlags_ReadOnly);
    std::error_code ec;
    auto const      absolute = std::filesystem::absolute(s.outputDirectory, ec);
    widgets::itemTooltip((ec ? folder : pathUtf8(absolute.lexically_normal())).c_str());
    if (!stacked) ImGui::SameLine(0.0f, gap);
    else alignControl();
    pushButtonColors(false);
    if (ImGui::Button(
            (changeLabel + "##export-folder-pick").c_str(),
            {stacked ? -FLT_MIN : buttonW, controlHeight()}
        )) {
        if (auto picked = playback::utils::pickFolder(s.outputDirectory)) s.outputDirectory = std::move(*picked);
    }
    ImGui::PopStyleColor(4);
    endCollapsibleCard();
}

void ExportPage::drawAdvancedCard(PanelContext const& ctx) {
    auto&             s     = mState.settings;
    std::string const title = "playback.refactorEditor.export.tabAdvanced"_tr();
    if (!beginCollapsibleCard({"##export-advanced", title.c_str()}, mState.advancedOpen)) return;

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

void ExportPage::drawFooter(PanelContext const& ctx) {
    auto const& state        = ctx.state;
    auto const& status       = state.exportStatus;
    bool const  exportActive = ex::isExportActive(status.state);
    auto const& s            = mState.settings;

    ImGui::Separator();
    if (mTimelineValid && mFrameCount > 0 && !mCaps) {
        // The estimate depends on the encoder, so it waits for detection.
        drawWrappedHint("playback.refactorEditor.export.encoderDetecting"_tr());
    } else if (mTimelineValid && mFrameCount > 0) {
        std::string const encoderName = ex::resolvedEncoderName(s, mCaps);
        std::string       line        = "playback.refactorEditor.export.estimateApprox"_tr(
            ex::formatByteRange(ex::estimateOutputBytes(s, mFrameCount, encoderName, &ex::userExportPresets().stats()))
        );
        line += "playback.refactorEditor.export.estimateBasis"_tr();
        if (auto const seconds = ex::estimateDurationSeconds(s, mFrameCount, ex::userExportPresets().stats())) {
            line += " · " + "playback.refactorEditor.export.estimateTime"_tr(shortDuration(*seconds));
        } else {
            line += " · " + "playback.refactorEditor.export.estimateTimeAfterStart"_tr();
        }
        drawWrappedHint(line);
    }
    if (!mReadiness.ready && mReadiness.issueLangKey) {
        drawNoticeLine(trKey(mReadiness.issueLangKey), theme::kWarning, ICON_WARNING);
    } else {
        ImGui::TextUnformatted(mReadiness.summary.c_str());
    }

    std::string const startLabel = std::string(ICON_EXPORT) + "  " + "playback.refactorEditor.export.export"_tr();
    ImGui::BeginDisabled(!mReadiness.ready || exportActive);
    pushButtonColors(true);
    bool const start = ImGui::Button((startLabel + "##export-start").c_str(), {-FLT_MIN, controlHeight()});
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();
    if (!mReadiness.ready && mReadiness.issueLangKey) widgets::itemTooltip(trKey(mReadiness.issueLangKey).c_str());
    if (start) {
        mCardsScroll.hold();
        mResume.startExport(static_cast<int>(status.state), std::filesystem::hash_value(status.outputPath));
        mState.normalizeNote.clear();
        auto jobs = mJobs;
        for (auto& job : jobs) {
            job.settings.outputName =
                ex::uniqueOutputName(job.settings.outputDirectory, job.settings.outputName, job.settings.container);
        }
        playback::state::EditorAction action{playback::state::EditorActionType::StartExport};
        action.exportJobs = std::move(jobs);
        ctx.submitAction(std::move(action));
    }
    if (status.state == ex::ExportState::Completed && !status.outputPath.empty()) {
        pushButtonColors(false);
        if (ImGui::Button(
                (std::string(ICON_FOLDER_OPEN) + "  " + "playback.refactorEditor.export.showInFolder"_tr()).c_str(),
                {-FLT_MIN, controlHeight()}
            )) {
            playback::utils::revealInExplorer(status.outputPath);
        }
        ImGui::PopStyleColor(4);
    }
}

void ExportPage::drawFormatTable(float panelLeftX) {
    if (!mFormatTableOpen) return;
    float const scale   = metrics::scale();
    float const anchorY = (mFormatButtonMin.y + mFormatButtonMax.y) * 0.5f;
    // Centred on the button with last frame's size, kept inside the preview.
    float top = anchorY - mFormatTableSize.y * 0.5f;
    if (mPreviewMax.y > mPreviewMin.y) {
        top = std::clamp(top, mPreviewMin.y, std::max(mPreviewMin.y, mPreviewMax.y - mFormatTableSize.y));
    }
    ImGui::SetNextWindowPos({panelLeftX - 12.0f * scale, top}, ImGuiCond_Always, {1.0f, 0.0f});
    ImGui::PushStyleColor(ImGuiCol_WindowBg, theme::kTooltipBg);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kTooltipBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10.0f * scale, 8.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * scale);
    ImGui::Begin(
        "##ExportFormatTable",
        nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings
            | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove
    );
    if (ImGui::BeginTable("##format-table", 4, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("playback.refactorEditor.export.format"_tr().c_str());
        ImGui::TableSetupColumn("playback.refactorEditor.export.videoCodec"_tr().c_str());
        ImGui::TableSetupColumn("playback.refactorEditor.export.formatTableAlpha"_tr().c_str());
        ImGui::TableSetupColumn("playback.refactorEditor.export.tabAudio"_tr().c_str());
        ImGui::TableHeadersRow();
        for (auto const container : kContainers) {
            std::string codecs;
            std::string alpha;
            for (auto const codec : ex::codecsForContainer(container)) {
                if (!codecs.empty()) codecs += ", ";
                codecs += ex::codecDisplayName(codec);
                if (!ex::supportsAlpha(container, codec)) continue;
                if (!alpha.empty()) alpha += ", ";
                if (codec == ex::ExportVideoCodec::ProRes) alpha += "ProRes 4444";
                else if (codec == ex::ExportVideoCodec::Png)
                    alpha += "playback.refactorEditor.export.formatTableAlphaSupported"_tr();
                else alpha += ex::codecDisplayName(codec);
            }
            if (alpha.empty()) alpha = "—";
            std::string audio;
            for (auto const codec : ex::audioCodecsForContainer(container)) {
                if (!audio.empty()) audio += ", ";
                audio += kAudioCodecLabels[static_cast<std::size_t>(codec)];
            }
            if (audio.empty()) audio = "playback.refactorEditor.export.formatTableSidecar"_tr();
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(containerLabel(container).c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(codecs.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(alpha.c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(audio.c_str());
        }
        ImGui::EndTable();
    }
    ImVec2 const winMin = ImGui::GetWindowPos();
    ImVec2 const winMax{winMin.x + ImGui::GetWindowSize().x, winMin.y + ImGui::GetWindowSize().y};
    mFormatTableSize   = ImGui::GetWindowSize();
    bool const hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    // Leader line from the popover's edge to the button that opened it.
    // Runs just above the format row and drops onto the "?" button, so it crosses no label or control.
    auto* const drawList = ImGui::GetForegroundDrawList();
    float const lineY = std::clamp(mFormatButtonMin.y - 4.0f * scale, winMin.y + 8.0f * scale, winMax.y - 8.0f * scale);
    float const buttonX   = std::round((mFormatButtonMin.x + mFormatButtonMax.x) * 0.5f);
    ImVec2 const points[] = {
        {winMax.x, lineY             },
        {buttonX,  lineY             },
        {buttonX,  mFormatButtonMin.y}
    };
    drawList->AddPolyline(points, 3, theme::kTooltipBorder, ImDrawFlags_None, std::max(1.0f, scale));
    drawList->AddCircleFilled(points[2], 2.5f * scale, theme::kTooltipBorder);

    bool const onButton = ImGui::IsMouseHoveringRect(mFormatButtonMin, mFormatButtonMax);
    if ((ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !hovered && !onButton)
        || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) widgets::consumeEscape();
        mFormatTableOpen = false;
    }
}

} // namespace playback::editor::ui

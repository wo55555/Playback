#include "ExportPage.h"

#include "ExportPageLayout.h"
#include "InspectorCards.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/core/i18n/I18n.h"
#include "playback/utils/PathUtf8.h"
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
#include "playback/exporting/ExportSummary.h"
#include "playback/game/System.h"
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/ui/HostUi.h"
#include "playback/utils/Log.h"
#include "playback/utils/ShellUtils.h"
#include "playback/utils/TimeUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace ex = playback::exporting;

namespace {

constexpr auto const& kFpsPresets        = ex::ExportFpsChoices;
constexpr char const* kExportLangPrefix  = "playback.refactorEditor.export.";
constexpr int         kMaxExportFps      = ex::MaxExportFps;
constexpr float       kMinLabelColumn    = 56.0f;
constexpr float       kMinControlWidth   = 120.0f;
constexpr float       kSegmentPad        = 8.0f;
constexpr float       kCompactSegmentPad = 4.0f;

float gLabelWidth = 0.0f;
// Window-local x of the current row's control column.
float gControlX = 0.0f;
// Window-local x where the current row starts.
float gRowStartX = 0.0f;
// Optional button height override for compact modal segments.
float gCompactControlHeight = 0.0f;

[[nodiscard]] export_layout::RowLayout rowLayoutFor(float avail) {
    return export_layout::rowLayout(avail, gLabelWidth, kMinLabelColumn, kMinControlWidth);
}

std::chrono::year_month_day today() {
    std::time_t const now   = std::time(nullptr);
    std::tm const     local = playback::utils::localTime(now);
    return std::chrono::year_month_day{
        std::chrono::year{local.tm_year + 1900},
        std::chrono::month{static_cast<unsigned>(local.tm_mon + 1)},
        std::chrono::day{static_cast<unsigned>(local.tm_mday)}
    };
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

std::string batchName(std::string const& desired, std::unordered_set<std::string>& used) {
    std::string const base      = ex::sanitizeFileName(desired);
    std::string       candidate = base;
    for (int n = 2; !used.insert(candidate).second; ++n) candidate = base + " (" + std::to_string(n) + ")";
    return candidate;
}

template <typename... Args>
std::string trExportOr(char const* subKey, char const* fallbackFmt, Args&&... args) {
    std::string const fullKey = std::string(kExportLangPrefix) + subKey;
    if (playback::i18n::Catalog::instance().hasKey(fullKey)) {
        return playback::i18n::tr(fullKey, std::forward<Args>(args)...);
    }
    if constexpr (sizeof...(Args) == 0) {
        return std::string(fallbackFmt);
    } else {
        try {
            return std::vformat(fallbackFmt, std::make_format_args(args...));
        } catch (std::format_error const&) {
            return std::string(fallbackFmt);
        }
    }
}

void pushPrimaryCtaStyle(bool disabled) {
    if (disabled) {
        ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonDisabled);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonDisabled);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonDisabled);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonDisabledText);
        ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonDisabledBorder);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonPrimary);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonPrimaryHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonPrimaryActive);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonPrimaryText);
        ImGui::PushStyleColor(ImGuiCol_Border, theme::kButtonPrimaryBorder);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, disabled ? 1.0f : ImGui::GetStyle().DisabledAlpha);
}

void popPrimaryCtaStyle() {
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(5);
}

void drawDashedLine(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 color, float dashLen, float gapLen, float thickness) {
    float const dx   = b.x - a.x;
    float const dy   = b.y - a.y;
    float const dist = std::hypot(dx, dy);
    if (dist <= 0.5f) return;
    float const ux    = dx / dist;
    float const uy    = dy / dist;
    float const cycle = std::max(1.0f, dashLen + gapLen);
    for (float t = 0.0f; t < dist; t += cycle) {
        float const tEnd = std::min(dist, t + dashLen);
        dl->AddLine({a.x + ux * t, a.y + uy * t}, {a.x + ux * tEnd, a.y + uy * tEnd}, color, thickness);
    }
}

void drawDashedRect(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 color, float dashLen, float gapLen, float thickness) {
    drawDashedLine(dl, min, {max.x, min.y}, color, dashLen, gapLen, thickness);
    drawDashedLine(dl, {max.x, min.y}, max, color, dashLen, gapLen, thickness);
    drawDashedLine(dl, max, {min.x, max.y}, color, dashLen, gapLen, thickness);
    drawDashedLine(dl, {min.x, max.y}, min, color, dashLen, gapLen, thickness);
}

void drawHatchedRect(
    ImDrawList* dl,
    ImVec2      min,
    ImVec2      max,
    ImU32       bgCol,
    ImU32       hatchCol,
    ImU32       borderCol,
    float       step,
    float       thickness
) {
    if (max.x <= min.x || max.y <= min.y) return;
    dl->AddRectFilled(min, max, bgCol);
    dl->PushClipRect(min, max, true);
    float const h = max.y - min.y;
    for (float x = min.x - h; x < max.x + h; x += std::max(2.0f, step)) {
        dl->AddLine({x, max.y}, {x + h, min.y}, hatchCol, thickness);
    }
    dl->PopClipRect();
    dl->AddRect(min, max, borderCol, 0.0f, 0, thickness);
}

float computeWidestExportLabel(bool supportsVideo, float scale, float ctrlH) {
    float widestLabel = 0.0f;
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
        widestLabel = std::max(widestLabel, ImGui::CalcTextSize(export_page_detail::trKey(key).c_str()).x);
    }
    if (supportsVideo) {
        widestLabel = std::max(
            widestLabel,
            ImGui::CalcTextSize("playback.refactorEditor.export.format"_tr().c_str()).x + 4.0f * scale + ctrlH
        );
    }
    return widestLabel;
}

} // namespace

namespace export_page_detail {

bool gSupportsVideoExport = true;
bool gSupportsSolidSky    = false;

void setSupportsVideoExport(bool supported) noexcept { gSupportsVideoExport = supported; }

bool supportsVideoExport() noexcept { return gSupportsVideoExport; }

void setSupportsSolidSky(bool supported) noexcept { gSupportsSolidSky = supported; }

bool supportsSolidSky() noexcept { return gSupportsSolidSky; }

std::vector<ex::ExportPreset> pngSequenceBuiltInPresets();

// Keys from the exporting layer are either full or relative to the export section.
std::string trKey(char const* key) {
    if (!key || *key == '\0') return {};
    std::string full = key;
    if (!full.starts_with("playback.")) full = kExportLangPrefix + full;
    auto text = playback::i18n::lookup(full);
    if (text != full) return text;
    // Older language packs may lack the capture-specific readiness messages.
    bool const zh = playback::i18n::Catalog::instance().activeLocale().starts_with("zh");
    if (full == "playback.refactorEditor.export.captureUnavailable") {
        return zh ? "导出时钟或画面采集尚未就绪。" : "The export clock or frame capture is not ready.";
    }
    if (full == "playback.refactorEditor.export.gameAudioUnavailable") {
        return zh ? "无法采集游戏音频。请关闭游戏音频开关后再导出。"
                  : "Game audio capture is unavailable. Turn off game audio to export.";
    }
    if (full == "playback.refactorEditor.export.gameAudioUnavailableShort") {
        return zh ? "游戏音频不可用" : "Game audio unavailable";
    }
    return text;
}

std::string pathUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return {reinterpret_cast<char const*>(u8.data()), u8.size()};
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

// "×" when the font has it, otherwise a plain "x".
char const* timesSign() { return ImGui::GetFont()->IsGlyphInFont(0x00D7) ? "×" : "x"; }

void pushButtonColors(bool active) {
    ImGui::PushStyleColor(ImGuiCol_Button, active ? theme::kButtonPrimary : theme::kButtonSubtle);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active ? theme::kButtonPrimaryHover : theme::kButtonSubtleHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active ? theme::kButtonPrimaryActive : theme::kButtonSubtleActive);
    ImGui::PushStyleColor(ImGuiCol_Text, active ? theme::kButtonPrimaryText : theme::kText);
}

void setLabelWidth(float width) { gLabelWidth = width; }

float labelColumn(float avail) { return rowLayoutFor(avail).labelWidth; }

// Narrow panels put the label above the control instead.
bool rowStacks(float avail) { return rowLayoutFor(avail).stacked; }

void setControlRow(float startX, float controlX) {
    gRowStartX = startX;
    gControlX  = controlX;
}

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

// Equal segments that stack when a label would not fit. A non-null reason grays that segment and becomes its tooltip.
bool segmented(
    char const*                  id,
    std::span<std::string const> labels,
    int&                         index,
    std::span<char const* const> reasons,
    std::span<std::string const> shortLabels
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
        playback::log::debug(
            game::activeContext(),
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
        float const btnH  = gCompactControlHeight > 0.0f ? gCompactControlHeight : metrics::control();
        if (ImGui::Button(shown[static_cast<std::size_t>(i)].c_str(), {width, btnH}) && i != index) {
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

} // namespace export_page_detail

void ExportPage::prepare(int totalTicks, bool ffmpegAvailable, int exportInTick, int exportOutTick) {
    bool const supportsVideo = ffmpegAvailable && playback::ui::traits().supportsVideoEncoding;
    export_page_detail::setSupportsVideoExport(supportsVideo);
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
    if (!supportsVideo && mState.settings.container != ex::ExportContainer::PngSequence) {
        mState.settings.container = ex::ExportContainer::PngSequence;
        settingsChanged();
    }
    ex::ensureExportResolution(mState.settings);
}

void ExportPage::ensureInitialized() {
    if (mInitialized) return;
    mInitialized = true;
    if (auto const paths = game::system::storagePaths(game::activeContext()); game::isOk(paths)) {
        ex::applyDefaultOutputDirectory(mState.settings, core::util::utf8ToPath(std::get<game::StoragePaths>(paths).exports));
    }
    bool const supportsVideo =
        export_page_detail::supportsVideoExport() && playback::ui::traits().supportsVideoEncoding;
    if (supportsVideo) {
        mCaps             = ex::detectedEncoderCapabilities();
        auto changes      = ex::initializeExportPage(mState, mCaps);
        mCustomResolution = false;
        if (changes.empty()) {
            mState.normalizeNote.clear();
            return;
        }
        mState.normalizeNote.show(std::move(changes), mState.settings);
        return;
    }
    mCaps.reset();
    auto const pngPresets    = export_page_detail::pngSequenceBuiltInPresets();
    auto const nativeIt      = std::find_if(pngPresets.begin(), pngPresets.end(), [](ex::ExportPreset const& preset) {
        return preset.id == "builtin.png-native";
    });
    bool const nativeSurface = playback::ui::traits().exportsAtNativeSurfaceSize;
    if (nativeSurface && nativeIt != pngPresets.end()) {
        selectPreset(*nativeIt);
    } else if (!pngPresets.empty()) {
        selectPreset(pngPresets.front());
    } else {
        mState.settings.container = ex::ExportContainer::PngSequence;
        settingsChanged();
    }
    ex::ensureExportResolution(mState.settings);
    mState.normalizeNote.clear();
}

void ExportPage::drainPendingFolderPick() {
    std::optional<std::filesystem::path> picked;
    {
        std::lock_guard lock(mPendingFolderPick->mutex);
        picked = std::move(mPendingFolderPick->path);
        mPendingFolderPick->path.reset();
    }
    if (picked) mState.settings.outputDirectory = std::move(*picked);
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

void ExportPage::updateReadiness(EditorFrameContext const& ctx) {
    auto const& state = ctx.state;
    if (!state.project) return;
    auto const& project       = *state.project;
    auto&       s             = mState.settings;
    auto const  traits        = playback::ui::traits();
    bool const  supportsVideo = state.capabilities.ffmpegVideoExport && traits.supportsVideoEncoding;
    export_page_detail::setSupportsVideoExport(supportsVideo);
    export_page_detail::setSupportsSolidSky(state.capabilities.supportsSolidSky);
    if (supportsVideo) {
        mCaps = ex::detectedEncoderCapabilities();
    } else {
        mCaps.reset();
    }
    ensureInitialized();
    drainPendingFolderPick();
    if (!supportsVideo && s.container != ex::ExportContainer::PngSequence) {
        s.container = ex::ExportContainer::PngSequence;
        settingsChanged();
    }
    if (!traits.supportsExternalAudio && s.externalAudio) {
        s.externalAudio = false;
    }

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
    int const  inTick     = ctx.ui.exportUi.startTick.value_or(-1);
    int const  outTick    = ctx.ui.exportUi.endTick.value_or(-1);
    bool const hasRange   = inTick >= 0 && outTick > inTick && outTick <= totalTicks;
    s.startTick           = hasRange ? inTick : 0;
    s.endTick             = hasRange ? outTick : totalTicks;
    s.frameRate           = {fps(), 1};
    s.videoCrf.reset();
    // 0×0 is the surface size here, and supersampleFits treats 0 as "does not fit", so keep SSAA at 1.
    if (traits.exportsAtNativeSurfaceSize) s.ssaa = 1;
    else if (!ex::supersampleFits(s.resolutionX, s.resolutionY, s.ssaa)) s.ssaa = 1;
    mState.normalizeNote.track(s);

    bool const timelapseTrackActive = keyframe::hasActiveTimelapseTrack(project);
    bool const fixedTimelapseActive = s.timelapse && !timelapseTrackActive;
    bool const hasExternalTracks    = audio::external::hasPlayableExternalAudio(project.audioTracks);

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
        mCompiledProject    = state.project;
        mCompiledJobs       = mJobs;
        mFrameCount         = 0;
        mTimelineValid      = !mJobs.empty();
        mPreflight          = ExportRangePreflight{};
        mPreflight.jobCount = static_cast<int>(mJobs.size());
        bool firstPlan      = true;
        for (auto const& job : mJobs) {
            auto const* scene    = state::editing::ClipOps::findScene(project, job.sceneId);
            auto const  compiled = scene ? ex::ExportPlanCompiler::compile(
                                              job.settings,
                                              state::editing::ClipOps::buildProjectForScene(project, *scene)
                                          )
                                         : ex::ExportPlanCompiler::compile(job.settings, project);
            if (!compiled) {
                mTimelineValid   = false;
                mPreflight.valid = false;
                break;
            }
            mFrameCount   += compiled.plan->frameCount;
            auto const& p  = *compiled.plan;
            if (firstPlan) {
                mPreflight.requestedStartTick = p.requestedStartTick;
                mPreflight.requestedEndTick   = p.requestedEndTick;
                mPreflight.effectiveStartTick = p.effectiveStartTick;
                mPreflight.effectiveEndTick   = p.effectiveEndTick;
                mPreflight.leadingGapTicks    = p.leadingGapTicks;
                mPreflight.trailingGapTicks   = p.trailingGapTicks;
                mPreflight.interiorGapTicks   = p.interiorGapTicks;
                firstPlan                     = false;
            } else {
                mPreflight.requestedStartTick  = std::min(mPreflight.requestedStartTick, p.requestedStartTick);
                mPreflight.requestedEndTick    = std::max(mPreflight.requestedEndTick, p.requestedEndTick);
                mPreflight.effectiveStartTick  = std::min(mPreflight.effectiveStartTick, p.effectiveStartTick);
                mPreflight.effectiveEndTick    = std::max(mPreflight.effectiveEndTick, p.effectiveEndTick);
                mPreflight.leadingGapTicks    += p.leadingGapTicks;
                mPreflight.trailingGapTicks   += p.trailingGapTicks;
                mPreflight.interiorGapTicks   += p.interiorGapTicks;
            }
        }
        mPreflight.valid = mTimelineValid && !firstPlan;
    }

    bool const        isPngOnly            = s.container == ex::ExportContainer::PngSequence || !supportsVideo;
    std::string const softwareSummaryLabel = isPngOnly
                                               ? std::string{}
                                               : (mCaps ? export_page_detail::trKey(ex::summarySoftwareLangKey())
                                                        : "playback.refactorEditor.export.encoderDetectingShort"_tr());
    mReadiness                             = ex::exportReadiness(
        base,
        mCaps,
        hasExternalTracks && traits.supportsExternalAudio,
        softwareSummaryLabel,
        ex::queryTransparentBackground(base, state.capabilities.supportsSolidSky),
        {.exportAvailable           = state.capabilities.videoExport,
                                     .gameAudioCaptureAvailable = traits.supportsGameAudioCapture}
    );
    if (mReadiness.ready) {
        bool const formatAvailable = s.container == ex::ExportContainer::PngSequence || supportsVideo;
        bool const nativeSize =
            traits.exportsAtNativeSurfaceSize && s.resolutionX == 0 && s.resolutionY == 0 && s.ssaa == 1;
        bool const validCapture = nativeSize
                               || ((s.resolutionX >= export_page_detail::kMinExportDimension
                                    && s.resolutionY >= export_page_detail::kMinExportDimension
                                    && ex::supersampleFits(s.resolutionX, s.resolutionY, s.ssaa))
                                   && s.warmupFrames <= static_cast<uint32_t>(export_page_detail::kMaxWarmupFrames)
                                   && s.extraRenders <= ex::MaxExportExtraRenders);
        char const* problem = nullptr;
        if (!formatAvailable) {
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

std::optional<int> ExportPage::adjustClipTargetTick() const noexcept {
    if (!mPreflight.valid || !mPreflight.hasGap()) return std::nullopt;
    if (mPreflight.leadingGapTicks > 0) return static_cast<int>(mPreflight.effectiveStartTick);
    if (mPreflight.trailingGapTicks > 0) return static_cast<int>(mPreflight.effectiveEndTick);
    return static_cast<int>(mPreflight.effectiveStartTick);
}

void ExportPage::handleResumeAndScroll(EditorFrameContext const& ctx) {
    auto const& state = ctx.state;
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
                playback::log::info(game::activeContext(), "Export page cards scroll after the export: nothing to restore");
            }
        }
    }
    updateReadiness(ctx);
}

void ExportPage::handleCardsScroll(EditorFrameContext const& ctx, float scale) {
    if (auto const target = mCardsScroll.frame(ImGui::GetScrollY(), ImGui::GetScrollMaxY())) {
        ImGui::SetScrollY(*target);
    }
    if (auto const outcome = std::exchange(mCardsScroll.outcome, std::nullopt); outcome && mLogScrollRestore) {
        mLogScrollRestore = false;
        playback::log::info(
            game::activeContext(),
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
    if (float const wheel = ImGui::GetIO().MouseWheel;
        wheel != 0.0f && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
        float const step       = std::min(ImGui::GetFontSize() * 5.0f, ImGui::GetWindowHeight() * 0.67f);
        float const nextScroll = std::clamp(ImGui::GetScrollY() - wheel * step, 0.0f, ImGui::GetScrollMaxY());
        mCardsScroll.setUserScroll(nextScroll);
        ImGui::SetScrollY(nextScroll);
    }
    // A finger drag is a left-button drag, which NoScrollWithMouse ignores. A desktop mouse keeps the wheel only.
    // Sample item-active on the press frame: ImGui later sets ActiveId to the window MoveId even for NoMove windows,
    // so a live IsAnyItemActive() stays true for a blank-space drag and the scroll never engages.
    ImGuiIO const& io    = ImGui::GetIO();
    bool const touchDown = io.MouseSource == ImGuiMouseSource_TouchScreen && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (touchDown && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        bool const blankHere = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && !ImGui::IsAnyItemActive();
        mCardsPressOnItem    = !blankHere;
    }
    if (touchDown && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
        float const delta = mCardsDragScroll.update(true, ImGui::GetMousePos().y, mCardsPressOnItem, scale);
        if (delta != 0.0f) {
            float const nextScroll = std::clamp(ImGui::GetScrollY() - delta, 0.0f, ImGui::GetScrollMaxY());
            mCardsScroll.setUserScroll(nextScroll);
            ImGui::SetScrollY(nextScroll);
        }
    } else {
        if (!touchDown) mCardsPressOnItem = false;
        (void)mCardsDragScroll.update(false, 0.0f, false, scale);
    }
    // Two fingers pan by the gesture delta when their centre is inside this cards area.
    if (ctx.gesture.twoFingerPanActive) {
        ImVec2 const center{ctx.gesture.pinchCenterX, ctx.gesture.pinchCenterY};
        ImVec2 const areaMin = ImGui::GetWindowPos();
        ImVec2 const areaMax{areaMin.x + ImGui::GetWindowSize().x, areaMin.y + ImGui::GetWindowSize().y};
        if (center.x >= areaMin.x && center.x < areaMax.x && center.y >= areaMin.y && center.y < areaMax.y) {
            float const nextScroll =
                std::clamp(ImGui::GetScrollY() - ctx.gesture.panDeltaY, 0.0f, ImGui::GetScrollMaxY());
            mCardsScroll.setUserScroll(nextScroll);
            ImGui::SetScrollY(nextScroll);
        }
    }
}

void ExportPage::triggerStartExport(EditorFrameContext const& ctx) {
    auto const& status = ctx.state.exportStatus;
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

void ExportPage::draw(EditorFrameContext const& ctx) {
    auto const& state = ctx.state;
    if (!state.project) return;
    handleResumeAndScroll(ctx);

    // Layout: the cards scroll, the footer stays pinned under them.
    float const scale = metrics::scale();
    float const ctrlH = metrics::control();
    ImGui::PushStyleVar(
        ImGuiStyleVar_FramePadding,
        {6.0f * scale, std::max(0.0f, (ctrlH - ImGui::GetFontSize()) * 0.5f)}
    );
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
    bool const supportsVideo =
        state.capabilities.ffmpegVideoExport && playback::ui::traits().supportsVideoEncoding;
    export_page_detail::setLabelWidth(computeWidestExportLabel(supportsVideo, scale, ctrlH));

    float const panelLeft = ImGui::GetWindowPos().x - metrics::rail();
    float const footerH   = mFooterHeight > 0.0f ? mFooterHeight : 110.0f * scale;
    float const cardsH    = std::max(80.0f * scale, ImGui::GetContentRegionAvail().y - footerH);
    // The footer stays put, so the inspector body never scrolls on this page. The cards area takes the wheel itself:
    // the cards are child windows of their own and the wheel has to reach it from any of them.
    ImGui::SetScrollY(0.0f);
    ImGui::BeginChild("##ExportCards", {0.0f, cardsH}, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollWithMouse);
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
    handleCardsScroll(ctx, scale);
    ImGui::EndChild();

    float const footerTop = ImGui::GetCursorPosY();
    drawFooter(ctx);
    mFooterHeight = ImGui::GetCursorPosY() - footerTop;
    if (supportsVideo) {
        drawFormatTable(mInspectorLeft > 0.0f ? mInspectorLeft : panelLeft);
    }
    ImGui::PopStyleVar(3);
}

void ExportPage::drawFooter(EditorFrameContext const& ctx) {
    auto const& state         = ctx.state;
    auto const& status        = state.exportStatus;
    bool const  exportActive  = ex::isExportActive(status.state);
    auto const& s             = mState.settings;
    auto const  traits        = playback::ui::traits();
    bool const  supportsVideo = state.capabilities.ffmpegVideoExport && traits.supportsVideoEncoding;
    bool const  isPngOnly     = s.container == ex::ExportContainer::PngSequence || !supportsVideo;
    bool const  encoderReady  = mCaps.has_value() || isPngOnly;
    float const ctrlH         = metrics::control();

    ImGui::Separator();
    if (mTimelineValid && mFrameCount > 0 && !encoderReady) {
        // The estimate depends on the encoder, so it waits for detection.
        drawWrappedHint("playback.refactorEditor.export.encoderDetecting"_tr());
    } else if (mTimelineValid && mFrameCount > 0) {
        auto const        stats       = ex::userExportStats();
        std::string const encoderName = ex::resolvedEncoderName(s, mCaps);
        uint32_t          nativeW     = 0;
        uint32_t          nativeH     = 0;
        if (traits.exportsAtNativeSurfaceSize && ImGui::GetCurrentContext() != nullptr) {
            ImVec2 const display = ImGui::GetIO().DisplaySize;
            if (display.x > 0.0f && display.y > 0.0f) {
                nativeW = static_cast<uint32_t>(std::lround(display.x));
                nativeH = static_cast<uint32_t>(std::lround(display.y));
            }
        }
        auto const  bytes = ex::estimateOutputBytes(s, mFrameCount, encoderName, &stats, nativeW, nativeH);
        std::string line;
        if (isPngOnly) {
            double const durationSec = static_cast<double>(mFrameCount) / static_cast<double>(std::max(1, fps()));
            line = "playback.refactorEditor.export.rangeDuration"_tr(durationSec, mFrameCount) + " · "
                 + "playback.refactorEditor.export.estimateApprox"_tr(ex::formatByteRange(bytes));
        } else {
            line  = "playback.refactorEditor.export.estimateApprox"_tr(ex::formatByteRange(bytes));
            line += "playback.refactorEditor.export.estimateBasis"_tr();
        }
        if (auto const seconds = ex::estimateDurationSeconds(s, mFrameCount, stats)) {
            line += " · " + "playback.refactorEditor.export.estimateTime"_tr(shortDuration(*seconds));
        } else {
            line += " · " + "playback.refactorEditor.export.estimateTimeAfterStart"_tr();
        }
        drawWrappedHint(line);
    }
    if (!mReadiness.ready && mReadiness.issueLangKey) {
        drawNoticeLine(export_page_detail::trKey(mReadiness.issueLangKey), theme::kWarning, ICON_WARNING);
    } else {
        ImGui::TextUnformatted(mReadiness.summary.c_str());
    }

    std::string const startLabel = std::string(ICON_EXPORT) + "  " + "playback.refactorEditor.export.export"_tr();
    bool const        disabled   = !mReadiness.ready || exportActive;
    ImGui::BeginDisabled(disabled);
    pushPrimaryCtaStyle(disabled);
    bool const start = ImGui::Button((startLabel + "##export-start").c_str(), {-FLT_MIN, ctrlH});
    popPrimaryCtaStyle();
    ImGui::EndDisabled();
    if (!mReadiness.ready && mReadiness.issueLangKey) {
        widgets::itemTooltip(export_page_detail::trKey(mReadiness.issueLangKey).c_str());
    }
    if (start) triggerStartExport(ctx);
    if (traits.supportsRevealPath && status.state == ex::ExportState::Completed && !status.outputPath.empty()) {
        export_page_detail::pushButtonColors(false);
        if (ImGui::Button(
                (std::string(ICON_FOLDER_OPEN) + "  " + "playback.refactorEditor.export.showInFolder"_tr()).c_str(),
                {-FLT_MIN, ctrlH}
            )) {
            playback::utils::revealInExplorer(status.outputPath);
        }
        ImGui::PopStyleColor(4);
    }
}

void ExportPage::drawCoverageComparison(EditorFrameContext const& /*ctx*/, float width, bool compact) {
    float const scale  = metrics::scale();
    float const cardW  = std::max(120.0f * scale, width);
    float const pad    = compact ? 8.0f * scale : 10.0f * scale;
    float const lineH  = ImGui::GetTextLineHeight();
    float const barH   = compact ? 10.0f * scale : 12.0f * scale;
    float const rowGap = compact ? 4.0f * scale : 6.0f * scale;

    ImVec2 const cardPos = ImGui::GetCursorScreenPos();
    auto* const  dl      = ImGui::GetWindowDrawList();

    if (!mPreflight.valid) {
        std::string const emptyMsg = trExportOr("coverageEmpty", "当前导出范围没有有效帧，请调整区间或启用片段");
        float const       wrapW    = std::max(40.0f, cardW - 2.0f * pad);
        ImVec2 const      textSz   = ImGui::CalcTextSize(emptyMsg.c_str(), nullptr, false, wrapW);
        float const       cardH    = pad * 2.0f + textSz.y;
        dl->AddRectFilled(cardPos, {cardPos.x + cardW, cardPos.y + cardH}, theme::kSurfaceRaised, 6.0f * scale);
        dl->AddRect(cardPos, {cardPos.x + cardW, cardPos.y + cardH}, theme::kBorderSubtle, 6.0f * scale);
        ImGui::Dummy({cardW, cardH});
        ImGui::SetCursorScreenPos({cardPos.x + pad, cardPos.y + pad});
        ImGui::PushTextWrapPos(cardPos.x + pad + wrapW);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
        ImGui::TextUnformatted(emptyMsg.c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::SetCursorScreenPos({cardPos.x, cardPos.y + cardH});
        ImGui::Dummy({0.0f, 0.0f});
        return;
    }

    if (!mPreflight.hasGap()) {
        std::string const hintText = trExportOr("coverageComplete", "完整覆盖所选导出范围");
        float const       padX     = compact ? 8.0f * scale : 10.0f * scale;
        float const       padY     = compact ? 5.0f * scale : 6.0f * scale;
        float const       dotR     = std::max(2.5f, 3.0f * scale);
        float const       dotGap   = 6.0f * scale;
        float const       textX    = cardPos.x + padX + dotR * 2.0f + dotGap;
        float const       textMaxW = std::max(40.0f, cardPos.x + cardW - padX - textX);
        ImVec2 const      textSz   = ImGui::CalcTextSize(hintText.c_str(), nullptr, false, textMaxW);
        float const       badgeH   = std::max(lineH + padY * 2.0f, textSz.y + padY * 2.0f);
        float const       rounding = 6.0f * scale;
        dl->AddRectFilled(
            cardPos,
            {cardPos.x + cardW, cardPos.y + badgeH},
            theme::withAlpha(theme::kSuccess, 0x14),
            rounding
        );
        dl->AddRect(
            cardPos,
            {cardPos.x + cardW, cardPos.y + badgeH},
            theme::withAlpha(theme::kSuccess, 0x2e),
            rounding
        );
        dl->AddCircleFilled(
            {cardPos.x + padX + dotR, cardPos.y + badgeH * 0.5f},
            dotR,
            theme::kSuccess
        );
        ImGui::Dummy({cardW, badgeH});
        ImGui::SetCursorScreenPos({textX, cardPos.y + (badgeH - textSz.y) * 0.5f});
        ImGui::PushTextWrapPos(textX + textMaxW);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kSuccess);
        ImGui::TextUnformatted(hintText.c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::SetCursorScreenPos({cardPos.x, cardPos.y + badgeH});
        ImGui::Dummy({0.0f, 0.0f});
        return;
    }

    std::string const reqLabel = trExportOr("requestedRange", "请求");
    std::string const effLabel = trExportOr("effectiveRange", "实际");
    std::string const reqTicks =
        std::to_string(mPreflight.requestedStartTick) + " - " + std::to_string(mPreflight.requestedEndTick) + "t";
    std::string const effTicks =
        std::to_string(mPreflight.effectiveStartTick) + " - " + std::to_string(mPreflight.effectiveEndTick) + "t";

    std::string hintText;
    ImU32       hintColor = theme::kGapWarning;
    if (mPreflight.leadingGapTicks > 0 && mPreflight.trailingGapTicks == 0 && mPreflight.interiorGapTicks == 0) {
        hintText = trExportOr(
            "coverageLeadingGap",
            "片头缺口 {} 刻，将从 {} 刻开始",
            mPreflight.leadingGapTicks,
            mPreflight.effectiveStartTick
        );
        hintColor = theme::kGapWarning;
    } else if (mPreflight.leadingGapTicks == 0 && mPreflight.trailingGapTicks > 0 && mPreflight.interiorGapTicks == 0) {
        hintText = trExportOr(
            "coverageTrailingGap",
            "片尾缺口 {} 刻，将在 {} 刻结束",
            mPreflight.trailingGapTicks,
            mPreflight.effectiveEndTick
        );
        hintColor = theme::kGapWarning;
    } else {
        hintText = trExportOr(
            "coverageMultiGap",
            "存在 {} 刻缺口，有效范围 {}–{} 刻",
            mPreflight.totalGapTicks(),
            mPreflight.effectiveStartTick,
            mPreflight.effectiveEndTick
        );
        hintColor = theme::kGapWarning;
    }

    float const  innerW = std::max(40.0f, cardW - 2.0f * pad);
    ImVec2 const hintSz = ImGui::CalcTextSize(hintText.c_str(), nullptr, false, innerW);
    float const  row1H  = lineH + 2.0f * scale + barH;
    float const  row2H  = lineH + 2.0f * scale + barH;
    float const  cardH  = pad * 2.0f + row1H + rowGap + row2H + rowGap + hintSz.y;

    dl->AddRectFilled(cardPos, {cardPos.x + cardW, cardPos.y + cardH}, theme::kSurfaceRaised, 6.0f * scale);
    dl->AddRect(cardPos, {cardPos.x + cardW, cardPos.y + cardH}, theme::kBorderSubtle, 6.0f * scale);
    ImGui::Dummy({cardW, cardH});

    int64_t const spanStart = std::min(mPreflight.requestedStartTick, mPreflight.effectiveStartTick);
    int64_t const spanEnd   = std::max(mPreflight.requestedEndTick, mPreflight.effectiveEndTick);
    int64_t const span      = std::max<int64_t>(1, spanEnd - spanStart);
    float const   barX      = cardPos.x + pad;
    float const   barW      = innerW;
    auto const    toX       = [&](int64_t tick) {
        float const t = static_cast<float>(std::clamp(tick - spanStart, int64_t{0}, span)) / static_cast<float>(span);
        return barX + barW * t;
    };

    // Row 1: requested range with gold dashed outline.
    float y = cardPos.y + pad;
    dl->AddText({barX, y}, theme::kTextSecondary, reqLabel.c_str());
    float const reqTicksW = ImGui::CalcTextSize(reqTicks.c_str()).x;
    dl->AddText({barX + barW - reqTicksW, y}, theme::kExportBracket, reqTicks.c_str());
    y += lineH + 2.0f * scale;
    dl->AddRectFilled({barX, y}, {barX + barW, y + barH}, theme::kInputBg, 3.0f * scale);
    float const reqX0 = toX(mPreflight.requestedStartTick);
    float const reqX1 = std::max(reqX0 + 2.0f * scale, toX(mPreflight.requestedEndTick));
    drawDashedRect(
        dl,
        {reqX0, y + 0.5f},
        {reqX1, y + barH - 0.5f},
        theme::kExportBracket,
        4.0f * scale,
        3.0f * scale,
        std::max(1.0f, 1.25f * scale)
    );

    // Row 2: effective range with 45-degree hatched orange gaps and gold solid effective segment.
    y += barH + rowGap;
    dl->AddText({barX, y}, theme::kTextSecondary, effLabel.c_str());
    float const effTicksW = ImGui::CalcTextSize(effTicks.c_str()).x;
    dl->AddText({barX + barW - effTicksW, y}, theme::kExportBracket, effTicks.c_str());
    y += lineH + 2.0f * scale;
    dl->AddRectFilled({barX, y}, {barX + barW, y + barH}, theme::kInputBg, 3.0f * scale);

    float const effX0 = toX(mPreflight.effectiveStartTick);
    float const effX1 = std::max(effX0 + 2.0f * scale, toX(mPreflight.effectiveEndTick));
    if (mPreflight.leadingGapTicks > 0 && effX0 > reqX0 + 1.0f) {
        drawHatchedRect(
            dl,
            {reqX0, y + 0.5f},
            {effX0, y + barH - 0.5f},
            theme::withAlpha(theme::kGapWarning, 0x22),
            theme::kGapHatch,
            theme::kGapWarning,
            5.0f * scale,
            std::max(1.0f, scale)
        );
    }
    if (mPreflight.trailingGapTicks > 0 && reqX1 > effX1 + 1.0f) {
        drawHatchedRect(
            dl,
            {effX1, y + 0.5f},
            {reqX1, y + barH - 0.5f},
            theme::withAlpha(theme::kGapWarning, 0x22),
            theme::kGapHatch,
            theme::kGapWarning,
            5.0f * scale,
            std::max(1.0f, scale)
        );
    }
    dl->AddRectFilled({effX0, y}, {effX1, y + barH}, theme::kExportBand, 2.0f * scale);
    dl->AddRect({effX0, y}, {effX1, y + barH}, theme::kExportBracket, 2.0f * scale, 0, std::max(1.0f, 1.5f * scale));
    if (mPreflight.interiorGapTicks > 0 && mPreflight.leadingGapTicks == 0 && mPreflight.trailingGapTicks == 0) {
        float const midX  = (effX0 + effX1) * 0.5f;
        float const markW = std::max(6.0f * scale, std::min(18.0f * scale, (effX1 - effX0) * 0.2f));
        drawHatchedRect(
            dl,
            {midX - markW * 0.5f, y + 1.0f},
            {midX + markW * 0.5f, y + barH - 1.0f},
            theme::withAlpha(theme::kGapWarning, 0x22),
            theme::kGapHatch,
            theme::kGapWarning,
            4.0f * scale,
            std::max(1.0f, scale)
        );
    }

    // Bottom hint line.
    y += barH + rowGap;
    ImGui::SetCursorScreenPos({barX, y});
    ImGui::PushTextWrapPos(barX + innerW);
    ImGui::PushStyleColor(ImGuiCol_Text, hintColor);
    ImGui::TextUnformatted(hintText.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::SetCursorScreenPos({cardPos.x, cardPos.y + cardH});
    ImGui::Dummy({0.0f, 0.0f});
}

void ExportPage::drawModalContent(EditorFrameContext const& ctx, ImTextureID previewTex, bool isCompact) {
    auto const& state = ctx.state;
    if (!state.project) return;
    handleResumeAndScroll(ctx);

    float const scale        = metrics::scale();
    float const compactScale = std::clamp(ImGui::GetIO().DisplaySize.x / 1280.0f, 0.72f, 1.45f);
    float const sScale       = isCompact ? compactScale : scale;
    float const ctrlH = isCompact ? std::min(metrics::control(), std::round(44.0f * compactScale)) : metrics::control();
    auto const& status        = state.exportStatus;
    bool const  exportActive  = ex::isExportActive(status.state);
    auto const  traits        = playback::ui::traits();
    bool const  supportsVideo = state.capabilities.ffmpegVideoExport && traits.supportsVideoEncoding;
    auto&       s             = mState.settings;

    if (isCompact) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 8.0f * compactScale});
    }
    ImGui::PushStyleVar(
        ImGuiStyleVar_FramePadding,
        {6.0f * sScale, std::max(0.0f, (ctrlH - ImGui::GetFontSize()) * 0.5f)}
    );
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
    export_page_detail::setLabelWidth(computeWidestExportLabel(supportsVideo, scale, ctrlH));

    float const availW    = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    bool const  twoColumn = !isCompact && availW >= 680.0f * scale;
    mModalCompact         = !twoColumn;

    float const footerH = mModalFooterHeight > 0.0f ? mModalFooterHeight : (ctrlH + 24.0f * scale);
    float const bodyH   = std::max(120.0f * scale, ImGui::GetContentRegionAvail().y - footerH);

    auto const drawAllCards = [&]() {
        drawPresetsCard();
        drawRangeCard(ctx);
        drawVideoCard(ctx);
        drawBackgroundCard(ctx);
        drawAudioCard(ctx);
        drawOutputCard();
        drawAdvancedCard(ctx);
        drawPresetPopups();
    };

    if (twoColumn) {
        float const colGap = 14.0f * scale;
        float const leftW  = std::floor((availW - colGap) * 0.46f);
        float const rightW = std::max(1.0f, availW - colGap - leftW);

        ImGui::BeginChild("##ExportModalLeft", {leftW, bodyH}, ImGuiChildFlags_None);
        float const prevAvailW      = ImGui::GetContentRegionAvail().x;
        bool const  coverageCompact = mPreflight.valid && !mPreflight.hasGap();
        float const badgeReserve    = ImGui::GetTextLineHeight() + 12.0f * scale + ImGui::GetStyle().ItemSpacing.y * 3.0f;
        float const maxPrevH        = coverageCompact ? std::max(90.0f * scale, bodyH - badgeReserve)
                                                      : std::max(90.0f * scale, bodyH * 0.56f);
        float       prevW           = prevAvailW;
        float       prevH      = std::round(prevW * 9.0f / 16.0f);
        if (prevH > maxPrevH) {
            prevH = maxPrevH;
            prevW = std::round(prevH * 16.0f / 9.0f);
        }
        ImVec2 const boxPos = ImGui::GetCursorScreenPos();
        float const  offX   = std::max(0.0f, (prevAvailW - prevW) * 0.5f);
        ImVec2 const pMin{boxPos.x + offX, boxPos.y};
        ImVec2 const pMax{pMin.x + prevW, pMin.y + prevH};
        auto* const  dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pMin, pMax, theme::kSurfaceCanvas, 6.0f * scale);
        if (previewTex != ImTextureID{}) {
            dl->AddImageRounded(previewTex, pMin, pMax, {0.0f, 0.0f}, {1.0f, 1.0f}, IM_COL32_WHITE, 6.0f * scale);
        } else {
            std::string const label = "16:9";
            ImVec2 const      sz    = ImGui::CalcTextSize(label.c_str());
            dl->AddText(
                {pMin.x + (prevW - sz.x) * 0.5f, pMin.y + (prevH - sz.y) * 0.5f},
                theme::kTextDim,
                label.c_str()
            );
        }
        dl->AddRect(pMin, pMax, theme::kBorderSubtle, 6.0f * scale);
        ImGui::Dummy({prevAvailW, prevH});
        ImGui::Spacing();
        drawCoverageComparison(ctx, prevAvailW, false);
        ImGui::EndChild();

        ImGui::SameLine(0.0f, colGap);

        ImGui::SetScrollY(0.0f);
        ImGui::BeginChild(
            "##ExportModalParams",
            {rightW, bodyH},
            ImGuiChildFlags_None,
            ImGuiWindowFlags_NoScrollWithMouse
        );
        drawAllCards();
        handleCardsScroll(ctx, scale);
        ImGui::EndChild();
    } else {
        ImGui::SetScrollY(0.0f);
        ImGui::BeginChild(
            "##ExportModalParams",
            {0.0f, bodyH},
            ImGuiChildFlags_None,
            ImGuiWindowFlags_NoScrollWithMouse
        );
        float const innerW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        // Clickable preset summary bar to toggle between compact and detailed views.
        std::string const resText =
            (s.resolutionX == 0 && s.resolutionY == 0)
                ? "playback.refactorEditor.export.nativeResolution"_tr()
                : (std::to_string(s.resolutionX) + export_page_detail::timesSign() + std::to_string(s.resolutionY));
        std::string const summaryBar =
            export_page_detail::containerLabel(s.container) + " · " + resText + " · " + std::to_string(fps()) + "fps";
        std::string const toggleText =
            mCompactShowDetails ? trExportOr("compactHideDetails", "收起") : trExportOr("compactShowDetails", "详情");
        ImGui::PushStyleColor(ImGuiCol_Button, theme::kSurfaceRaised);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kSurfaceHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kSurfaceActive);
        if (ImGui::Button((summaryBar + "  [" + toggleText + "]##export-compact-summary").c_str(), {innerW, ctrlH})) {
            mCompactShowDetails = !mCompactShowDetails;
        }
        ImGui::PopStyleColor(3);
        ImGui::Spacing();

        if (!mCompactShowDetails) {
            auto const&      project      = *state.project;
            auto const       orderedClips = state::editing::ClipOps::collectAllClipsWithCamera(project);
            std::array const labels{
                "playback.refactorEditor.export.rangeEnabledClipsShort"_tr(),
                "playback.refactorEditor.export.rangeSequenceInOutShort"_tr(),
                "playback.refactorEditor.export.rangeSingleClipShort"_tr(),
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
            int mode              = static_cast<int>(s.rangeMode);
            gCompactControlHeight = ctrlH;
            if (export_page_detail::segmented("##compact-range-mode", labels, mode, reasons)) {
                s.rangeMode = static_cast<ex::ExportRangeMode>(mode);
            }
            gCompactControlHeight = 0.0f;
            if (s.rangeMode == ex::ExportRangeMode::SequenceInOut) {
                int const   totalTicks = std::max(0, state.totalTicks);
                int const   start      = static_cast<int>(s.startTick);
                int const   end        = static_cast<int>(s.endTick);
                float const gap        = 6.0f * compactScale;
                float const halfW      = std::floor((innerW - gap) * 0.5f);
                ImGui::PushStyleColor(ImGuiCol_Border, theme::withAlpha(theme::kExportBracket, 0x80));
                export_page_detail::pushButtonColors(false);
                if (ImGui::Button(
                        ("playback.refactorEditor.export.startRangeChip"_tr(widgets::formatTick(start))
                         + "##compact-in")
                            .c_str(),
                        {halfW, ctrlH}
                    )) {
                    ctx.dispatch(
                        state::editor::actions::OpenTickInput{
                            state::editor::TickInputTarget::ExportIn,
                            start,
                            0,
                            totalTicks
                        }
                    );
                }
                ImGui::PopStyleColor(4);
                ImGui::SameLine(0.0f, gap);
                export_page_detail::pushButtonColors(false);
                if (ImGui::Button(
                        ("playback.refactorEditor.export.endRangeChip"_tr(widgets::formatTick(end)) + "##compact-out")
                            .c_str(),
                        {-FLT_MIN, ctrlH}
                    )) {
                    ctx.dispatch(
                        state::editor::actions::OpenTickInput{
                            state::editor::TickInputTarget::ExportOut,
                            end,
                            0,
                            totalTicks
                        }
                    );
                }
                ImGui::PopStyleColor(4);
                ImGui::PopStyleColor();
            }
            ImGui::Spacing();
            drawCoverageComparison(ctx, innerW, true);
        } else {
            drawCoverageComparison(ctx, innerW, true);
            ImGui::Spacing();
            drawAllCards();
        }
        handleCardsScroll(ctx, scale);
        ImGui::EndChild();
    }

    // Pinned modal footer.
    float const footerTop = ImGui::GetCursorPosY();
    ImGui::Separator();
    ImGui::Spacing();
    bool const        hasGap      = mPreflight.valid && mPreflight.hasGap();
    bool const        ctaDisabled = !mReadiness.ready || exportActive;
    std::string const ctaLabel    = std::string(ICON_EXPORT) + "  "
                               + (hasGap ? trExportOr(
                                               "startEffectiveRange",
                                               "按 {}–{} 导出",
                                               mPreflight.effectiveStartTick,
                                               mPreflight.effectiveEndTick
                                           )
                                         : "playback.refactorEditor.export.export"_tr());

    if (twoColumn) {
        float const ctaW      = std::max(150.0f * scale, ImGui::CalcTextSize(ctaLabel.c_str()).x + 28.0f * scale);
        float const leftAreaW = std::max(1.0f, availW - ctaW - 12.0f * scale);
        ImGui::BeginGroup();
        if (!mReadiness.ready && mReadiness.issueLangKey) {
            drawNoticeLine(export_page_detail::trKey(mReadiness.issueLangKey), theme::kWarning, ICON_WARNING);
        } else if (hasGap) {
            std::string const gapSummary = trExportOr(
                "summaryGapShort",
                "存在 {} 刻缺口，将导出 {}–{} 刻",
                mPreflight.totalGapTicks(),
                mPreflight.effectiveStartTick,
                mPreflight.effectiveEndTick
            );
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + leftAreaW);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kGapWarning);
            ImGui::TextUnformatted(gapSummary.c_str());
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
            ImGui::SameLine(0.0f, 8.0f * scale);
            export_page_detail::pushButtonColors(false);
            if (ImGui::Button((trExportOr("adjustClip", "调整片段") + "##modal-adjust-clip").c_str())) {
                mAdjustClipRequested = true;
            }
            ImGui::PopStyleColor(4);
        } else if (mPreflight.valid) {
            std::string const completeSummary = trExportOr("summaryComplete", "完整覆盖 · {}", mReadiness.summary);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + leftAreaW);
            ImGui::TextUnformatted(completeSummary.c_str());
            ImGui::PopTextWrapPos();
        } else {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + leftAreaW);
            ImGui::TextUnformatted(mReadiness.summary.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::EndGroup();
        ImGui::SameLine(availW - ctaW);
        ImGui::BeginDisabled(ctaDisabled);
        pushPrimaryCtaStyle(ctaDisabled);
        if (ImGui::Button((ctaLabel + "##modal-export-start").c_str(), {ctaW, ctrlH})) {
            triggerStartExport(ctx);
        }
        popPrimaryCtaStyle();
        ImGui::EndDisabled();
    } else {
        if (!mReadiness.ready && mReadiness.issueLangKey) {
            drawNoticeLine(export_page_detail::trKey(mReadiness.issueLangKey), theme::kWarning, ICON_WARNING);
        }
        if (hasGap) {
            float const gap    = 8.0f * scale;
            float const adjW   = std::floor((availW - gap) * 0.36f);
            float const startW = std::max(1.0f, availW - gap - adjW);
            export_page_detail::pushButtonColors(false);
            if (ImGui::Button(
                    (trExportOr("adjustClip", "调整片段") + "##compact-adjust-clip").c_str(),
                    {adjW, ctrlH}
                )) {
                mAdjustClipRequested = true;
            }
            ImGui::PopStyleColor(4);
            ImGui::SameLine(0.0f, gap);
            ImGui::BeginDisabled(ctaDisabled);
            pushPrimaryCtaStyle(ctaDisabled);
            if (ImGui::Button((ctaLabel + "##compact-export-start").c_str(), {startW, ctrlH})) {
                triggerStartExport(ctx);
            }
            popPrimaryCtaStyle();
            ImGui::EndDisabled();
        } else {
            ImGui::BeginDisabled(ctaDisabled);
            pushPrimaryCtaStyle(ctaDisabled);
            if (ImGui::Button((ctaLabel + "##compact-export-start").c_str(), {-FLT_MIN, ctrlH})) {
                triggerStartExport(ctx);
            }
            popPrimaryCtaStyle();
            ImGui::EndDisabled();
        }
    }
    mModalFooterHeight = ImGui::GetCursorPosY() - footerTop;
    mModalCompact      = false;

    if (supportsVideo) drawFormatTable(0.0f);
    ImGui::PopStyleVar(3);
    if (isCompact) {
        ImGui::PopStyleVar();
    }
}

void ExportPage::drawFormatTable(float panelLeftX) {
    if (!mFormatTableOpen) return;
    float const  scale    = metrics::scale();
    float const  margin   = 12.0f * scale;
    ImVec2 const display  = ImGui::GetIO().DisplaySize;
    float const  safeMinX = margin;
    float const  safeMaxX = std::max(safeMinX + 1.0f, display.x - margin);
    float const  safeMinY = margin;
    float const  safeMaxY = std::max(safeMinY + 1.0f, display.y - margin);
    float const  anchorY  = (mFormatButtonMin.y + mFormatButtonMax.y) * 0.5f;

    float posX = 0.0f;
    if (panelLeftX > 0.0f && panelLeftX - margin - mFormatTableSize.x >= safeMinX) {
        posX = panelLeftX - margin - mFormatTableSize.x;
    } else if (mFormatButtonMax.x + margin + mFormatTableSize.x <= safeMaxX) {
        posX = mFormatButtonMax.x + margin;
    } else {
        posX = std::clamp(
            mFormatButtonMin.x - margin - mFormatTableSize.x,
            safeMinX,
            std::max(safeMinX, safeMaxX - mFormatTableSize.x)
        );
    }

    float top = anchorY - mFormatTableSize.y * 0.5f;
    if (panelLeftX > 0.0f && mPreviewMax.y > mPreviewMin.y) {
        float const minY = std::max(safeMinY, mPreviewMin.y);
        float const maxY = std::min(safeMaxY, mPreviewMax.y);
        top              = std::clamp(top, minY, std::max(minY, maxY - mFormatTableSize.y));
    } else {
        top = std::clamp(top, safeMinY, std::max(safeMinY, safeMaxY - mFormatTableSize.y));
    }
    ImGui::SetNextWindowPos({posX, top}, ImGuiCond_Always, {0.0f, 0.0f});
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
        for (auto const container : export_page_detail::kContainers) {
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
                audio += export_page_detail::kAudioCodecLabels[static_cast<std::size_t>(codec)];
            }
            if (audio.empty()) audio = "playback.refactorEditor.export.formatTableSidecar"_tr();
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(export_page_detail::containerLabel(container).c_str());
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

    // Leader line from the popover's edge to the button that opened it when non-overlapping.
    if (winMax.x <= mFormatButtonMin.x || winMin.x >= mFormatButtonMax.x) {
        auto* const drawList = ImGui::GetForegroundDrawList();
        float const lineY =
            std::clamp(mFormatButtonMin.y - 4.0f * scale, winMin.y + 8.0f * scale, winMax.y - 8.0f * scale);
        float const  buttonX  = std::round((mFormatButtonMin.x + mFormatButtonMax.x) * 0.5f);
        float const  edgeX    = winMax.x <= mFormatButtonMin.x ? winMax.x : winMin.x;
        ImVec2 const points[] = {
            {edgeX,   lineY             },
            {buttonX, lineY             },
            {buttonX, mFormatButtonMin.y}
        };
        drawList->AddPolyline(points, 3, theme::kTooltipBorder, ImDrawFlags_None, std::max(1.0f, scale));
        drawList->AddCircleFilled(points[2], 2.5f * scale, theme::kTooltipBorder);
    }

    bool const onButton = ImGui::IsMouseHoveringRect(mFormatButtonMin, mFormatButtonMax);
    if ((ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !hovered && !onButton)
        || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) widgets::consumeEscape();
        mFormatTableOpen = false;
    }
}

} // namespace playback::editor::ui

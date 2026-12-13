#include "ExportPage.h"

#include "ExportPageLayout.h"
#include "InspectorCards.h"
#include "playback/core/i18n/I18n.h"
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
#include "playback/keyframe/TimelapseTimelineEvaluator.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/utils/ShellUtils.h"
#include "playback/utils/TimeUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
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

} // namespace

namespace export_page_detail {

bool gSupportsVideoExport = true;

void setSupportsVideoExport(bool supported) noexcept { gSupportsVideoExport = supported; }

bool supportsVideoExport() noexcept { return gSupportsVideoExport; }

std::vector<ex::ExportPreset> pngSequenceBuiltInPresets();

// Keys from the exporting layer are either full or relative to the export section.
std::string trKey(char const* key) {
    if (!key || *key == '\0') return {};
    std::string full = key;
    if (!full.starts_with("playback.")) full = kExportLangPrefix + full;
    return playback::i18n::lookup(full);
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
    ImGui::PushStyleColor(ImGuiCol_Button, active ? theme::kAccent : theme::kButtonSubtle);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active ? theme::kAccentHover : theme::kButtonSubtleHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active ? theme::kAccent : theme::kButtonSubtleActive);
    ImGui::PushStyleColor(ImGuiCol_Text, active ? theme::kIconHighlight : theme::kText);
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
        ports::logDebug(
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
        if (ImGui::Button(shown[static_cast<std::size_t>(i)].c_str(), {width, metrics::control()}) && i != index) {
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
    bool const supportsVideo = ffmpegAvailable && ports::platformHost().traits().supportsVideoEncoding;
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
    ex::applyDefaultOutputDirectory(mState.settings, ports::platformHost().exportRootDir());
    bool const supportsVideo =
        export_page_detail::supportsVideoExport() && ports::platformHost().traits().supportsVideoEncoding;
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
    auto const pngPresets = export_page_detail::pngSequenceBuiltInPresets();
    auto const nativeIt   = std::find_if(pngPresets.begin(), pngPresets.end(), [](ex::ExportPreset const& preset) {
        return preset.id == "builtin.png-native";
    });
    bool const nativeSurface = ports::platformHost().traits().exportsAtNativeSurfaceSize;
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
    auto const  traits        = ports::platformHost().traits();
    bool const  supportsVideo = state.capabilities.ffmpegVideoExport && traits.supportsVideoEncoding;
    export_page_detail::setSupportsVideoExport(supportsVideo);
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
    if (!traits.supportsGameAudioCapture && s.audio) {
        s.audio = false;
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
        ex::queryTransparentBackground(base)
    );
    if (mReadiness.ready) {
        bool const formatAvailable = s.container == ex::ExportContainer::PngSequence || supportsVideo;
        bool const nativeSize      = traits.exportsAtNativeSurfaceSize && s.resolutionX == 0 && s.resolutionY == 0
                               && s.ssaa == 1;
        bool const validCapture = nativeSize
                               || (s.resolutionX >= export_page_detail::kMinExportDimension
                                   && s.resolutionY >= export_page_detail::kMinExportDimension
                                   && ex::supersampleFits(s.resolutionX, s.resolutionY, s.ssaa))
                               && s.warmupFrames <= static_cast<uint32_t>(export_page_detail::kMaxWarmupFrames)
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

void ExportPage::draw(EditorFrameContext const& ctx) {
    auto const& state = ctx.state;
    if (!state.project) return;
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
                ports::logInfo("Export page cards scroll after the export: nothing to restore");
            }
        }
    }
    updateReadiness(ctx);

    // Layout: the cards scroll, the footer stays pinned under them.
    float const scale = metrics::scale();
    float const ctrlH = metrics::control();
    ImGui::PushStyleVar(
        ImGuiStyleVar_FramePadding,
        {6.0f * scale, std::max(0.0f, (ctrlH - ImGui::GetFontSize()) * 0.5f)}
    );
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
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
    bool const supportsVideo =
        state.capabilities.ffmpegVideoExport && ports::platformHost().traits().supportsVideoEncoding;
    if (supportsVideo) {
        // The format label carries the "?" button.
        widestLabel = std::max(
            widestLabel,
            ImGui::CalcTextSize("playback.refactorEditor.export.format"_tr().c_str()).x + 4.0f * scale + ctrlH
        );
    }
    export_page_detail::setLabelWidth(widestLabel);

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
        ports::logInfo(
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
        float const step       = std::min(ImGui::GetFontSize() * 5.0f, ImGui::GetWindowHeight() * 0.67f);
        float const nextScroll = std::clamp(ImGui::GetScrollY() - wheel * step, 0.0f, ImGui::GetScrollMaxY());
        mCardsScroll.setUserScroll(nextScroll);
        ImGui::SetScrollY(nextScroll);
    }
    // A finger drag is a left-button drag, which NoScrollWithMouse ignores. A desktop mouse keeps the wheel only.
    // Sample item-active on the press frame: ImGui later sets ActiveId to the window MoveId even for NoMove windows,
    // so a live IsAnyItemActive() stays true for a blank-space drag and the scroll never engages.
    ImGuiIO const& io = ImGui::GetIO();
    bool const touchDown = io.MouseSource == ImGuiMouseSource_TouchScreen && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (touchDown && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        // Only a press that starts on blank space of this cards area may scroll. A widget press (here or elsewhere)
        // latches blocked; the window MoveId is not ActiveId yet on this frame.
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
    auto const  traits        = ports::platformHost().traits();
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
        auto const bytes = ex::estimateOutputBytes(s, mFrameCount, encoderName, &stats, nativeW, nativeH);
        std::string line;
        if (isPngOnly) {
            double const durationSec = static_cast<double>(mFrameCount) / static_cast<double>(std::max(1, fps()));
            line                      = "playback.refactorEditor.export.rangeDuration"_tr(durationSec, mFrameCount)
                 + " · " + "playback.refactorEditor.export.estimateApprox"_tr(ex::formatByteRange(bytes));
        } else {
            line = "playback.refactorEditor.export.estimateApprox"_tr(ex::formatByteRange(bytes));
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
    ImGui::BeginDisabled(!mReadiness.ready || exportActive);
    export_page_detail::pushButtonColors(true);
    bool const start = ImGui::Button((startLabel + "##export-start").c_str(), {-FLT_MIN, ctrlH});
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();
    if (!mReadiness.ready && mReadiness.issueLangKey) {
        widgets::itemTooltip(export_page_detail::trKey(mReadiness.issueLangKey).c_str());
    }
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

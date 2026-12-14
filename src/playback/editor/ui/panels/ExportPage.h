#pragma once

#include "playback/editor/ui/EditorFrameContext.h"
#include "playback/editor/ui/panels/ExportPageLayout.h"
#include "playback/exporting/ExportPageModel.h"

#include "imgui.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {

namespace export_page_detail {

constexpr exporting::ExportContainer kContainers[] = {
    exporting::ExportContainer::Mp4,
    exporting::ExportContainer::Mkv,
    exporting::ExportContainer::Mov,
    exporting::ExportContainer::WebM,
    exporting::ExportContainer::Gif,
    exporting::ExportContainer::PngSequence,
};
constexpr char const* kAudioCodecLabels[] = {"AAC", "Opus", "FLAC"};
constexpr int         kMaxWarmupFrames    = 3600;
constexpr int         kMinExportDimension = 16;

[[nodiscard]] std::string trKey(char const* key);
[[nodiscard]] std::string pathUtf8(std::filesystem::path const& path);
[[nodiscard]] std::string containerLabel(exporting::ExportContainer container);
[[nodiscard]] char const* timesSign();

void                pushButtonColors(bool active);
void                setLabelWidth(float width);
[[nodiscard]] float labelColumn(float avail);
[[nodiscard]] bool  rowStacks(float avail);
void                setControlRow(float startX, float controlX);
void                alignControl();
void                rowLabel(char const* label);
bool                segmented(
                   char const*                  id,
                   std::span<std::string const> labels,
                   int&                         index,
                   std::span<char const* const> reasons,
                   std::span<std::string const> shortLabels = {}
               );

} // namespace export_page_detail

// The inspector's export page. Owns every export setting; the open commands preset its range before showing it.
class ExportPage {
public:
    struct ExportRangePreflight {
        bool    valid{false};
        int64_t requestedStartTick{0};
        int64_t requestedEndTick{0};
        int64_t effectiveStartTick{0};
        int64_t effectiveEndTick{0};
        int64_t leadingGapTicks{0};
        int64_t trailingGapTicks{0};
        int64_t interiorGapTicks{0};
        int     jobCount{0};

        [[nodiscard]] int64_t totalGapTicks() const noexcept {
            return leadingGapTicks + trailingGapTicks + interiorGapTicks;
        }

        [[nodiscard]] bool hasGap() const noexcept { return totalGapTicks() > 0; }
    };

    void draw(EditorFrameContext const& ctx);
    void drawModalContent(EditorFrameContext const& ctx, ImTextureID previewTex, bool isCompact);

    // Range from the timeline's export points; a valid in/out pair starts on 入点到出点.
    void prepare(int totalTicks, bool ffmpegAvailable, int exportInTick, int exportOutTick);
    void presetSingleClip(std::string const& clipId);
    void presetScene(std::string const& sceneId, std::string const& activeSceneId, std::size_t sceneCount);

    // The preview's screen rectangle, which the format popover stays inside. Set before draw().
    // inspectorLeft is the inspector panel's left edge; the popover keeps 12 px away from it.
    void setPreviewArea(ImVec2 min, ImVec2 max, float inspectorLeft) {
        mPreviewMin    = min;
        mPreviewMax    = max;
        mInspectorLeft = inspectorLeft;
    }

    [[nodiscard]] int fps() const;
    // Brings the settings in line with the project and recomputes the summary and whether the export could start.
    // Runs every frame whether or not the page is shown; the timeline plans are compiled again only when the
    // project or the jobs change.
    void                                            updateReadiness(EditorFrameContext const& ctx);
    [[nodiscard]] exporting::ExportReadiness const& readiness() const { return mReadiness; }
    [[nodiscard]] ExportRangePreflight const&       preflight() const noexcept { return mPreflight; }
    // True once after the 背景 card's link asked for the world page.
    [[nodiscard]] bool takeWorldPageRequest() { return std::exchange(mWorldPageRequested, false); }
    [[nodiscard]] bool               takeAdjustClipRequest() { return std::exchange(mAdjustClipRequested, false); }
    [[nodiscard]] std::optional<int> adjustClipTargetTick() const noexcept;

private:
    enum class PresetDialog : uint8_t { None, Save, Rename, Delete };

    struct PendingFolderPick {
        std::mutex                           mutex;
        std::optional<std::filesystem::path> path;
    };

    void drawPresetsCard();
    void drawPresetPopups();
    void selectPreset(exporting::ExportPreset const& preset);
    void openPresetDialog(PresetDialog dialog, std::string targetId, std::string const& name);
    void savePresetStore();
    void drawRangeCard(EditorFrameContext const& ctx);
    void drawVideoCard(EditorFrameContext const& ctx);
    void drawBackgroundCard(EditorFrameContext const& ctx);
    void drawAudioCard(EditorFrameContext const& ctx);
    void drawOutputCard();
    void drawAdvancedCard(EditorFrameContext const& ctx);
    void drawFooter(EditorFrameContext const& ctx);
    void drawCoverageComparison(EditorFrameContext const& ctx, float width, bool compact);
    void drawFormatTable(float panelLeftX);
    void handleResumeAndScroll(EditorFrameContext const& ctx);
    void handleCardsScroll(EditorFrameContext const& ctx, float scale);
    void triggerStartExport(EditorFrameContext const& ctx);
    void settingsChanged();
    void ensureInitialized();
    void drainPendingFolderPick();

    exporting::ExportPageState                    mState;
    std::optional<exporting::EncoderCapabilities> mCaps;
    exporting::ExportReadiness                    mReadiness;
    ExportRangePreflight                          mPreflight;
    std::vector<state::QueuedExportJob>           mJobs;
    uint64_t                                      mFrameCount{};
    bool                                          mTimelineValid{};
    // What mFrameCount and mTimelineValid were compiled from.
    std::weak_ptr<state::editing::model::EditorStateExt const> mCompiledProject;
    std::vector<state::QueuedExportJob>                        mCompiledJobs;
    bool                                                       mRangeOpen{true};
    bool                                                       mVideoOpen{true};
    bool                                                       mBackgroundOpen{true};
    bool                                                       mOutputOpen{true};
    bool                                                       mFormatTableOpen{};
    bool                                                       mCustomResolution{};
    ImVec2                                                     mFormatButtonMin{};
    ImVec2                                                     mFormatButtonMax{};
    ImVec2                                                     mFormatTableSize{};
    ImVec2                                                     mPreviewMin{};
    ImVec2                                                     mPreviewMax{};
    float                                                      mInspectorLeft{};
    bool                                                       mInitialized{};
    float                                                      mFooterHeight{};
    float                                                      mModalFooterHeight{};
    bool                                                       mCompactShowDetails{};
    bool                                                       mModalCompact{};
    bool                                                       mAdjustClipRequested{};
    export_layout::ScrollKeeper                                mCardsScroll;
    export_layout::DragScroll                                  mCardsDragScroll;
    // Sampled on the touch press frame, before ImGui claims the window MoveId. Live IsAnyItemActive() is true for the
    // whole drag even on blank space.
    bool                                                       mCardsPressOnItem{};
    export_layout::ResumeWatch                                 mResume;
    bool                                                       mLogScrollRestore{};
    int                                                        mTickDraftIn{};
    int                                                        mTickDraftOut{};
    bool                                                       mPresetsOpen{true};
    PresetDialog                                               mPresetDialog{PresetDialog::None};
    bool                                                       mPresetDialogPending{};
    bool                                                       mPresetMenuPending{};
    bool                                                       mPresetMenuVisible{};
    std::string                                                mPresetTargetId;
    std::array<char, 128>                                      mPresetNameBuffer{};
    std::string                                                mPresetStoreError;
    ImVec2                                                     mPresetMenuMin{};
    ImVec2                                                     mPresetMenuMax{};
    int                                                        mRangeDragTick{-1};
    bool                                                       mWorldPageRequested{};
    std::shared_ptr<PendingFolderPick> mPendingFolderPick{std::make_shared<PendingFolderPick>()};
};

} // namespace playback::editor::ui

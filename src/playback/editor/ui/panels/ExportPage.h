#pragma once

#include "playback/editor/ui/PanelContext.h"
#include "playback/editor/ui/panels/ExportPageLayout.h"
#include "playback/exporting/ExportPageModel.h"

#include "imgui.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::editor::ui {

// The inspector's export page. Owns every export setting; the open commands preset its range before showing it.
class ExportPage {
public:
    void draw(PanelContext const& ctx);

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
    void                                            updateReadiness(PanelContext const& ctx);
    [[nodiscard]] exporting::ExportReadiness const& readiness() const { return mReadiness; }
    // True once after the 背景 card's link asked for the world page.
    [[nodiscard]] bool takeWorldPageRequest() { return std::exchange(mWorldPageRequested, false); }

private:
    enum class PresetDialog : uint8_t { None, Save, Rename, Delete };

    void drawPresetsCard();
    void drawPresetPopups();
    void selectPreset(exporting::ExportPreset const& preset);
    void openPresetDialog(PresetDialog dialog, std::string targetId, std::string const& name);
    void savePresetStore();
    void drawRangeCard(PanelContext const& ctx);
    void drawVideoCard(PanelContext const& ctx);
    void drawBackgroundCard(PanelContext const& ctx);
    void drawAudioCard(PanelContext const& ctx);
    void drawOutputCard();
    void drawAdvancedCard(PanelContext const& ctx);
    void drawFooter(PanelContext const& ctx);
    void drawFormatTable(float panelLeftX);
    void settingsChanged();
    void ensureInitialized();

    exporting::ExportPageState                    mState;
    std::optional<exporting::EncoderCapabilities> mCaps;
    exporting::ExportReadiness                    mReadiness;
    std::vector<state::QueuedExportJob>           mJobs;
    uint64_t                                      mFrameCount{};
    bool                                          mTimelineValid{};
    // What mFrameCount and mTimelineValid were compiled from.
    std::weak_ptr<state::editing::model::EditorStateExt const> mCompiledProject;
    std::vector<state::QueuedExportJob>                        mCompiledJobs;
    bool                                          mRangeOpen{true};
    bool                                          mVideoOpen{true};
    bool                                          mBackgroundOpen{true};
    bool                                          mOutputOpen{true};
    bool                                          mFormatTableOpen{};
    bool                                          mCustomResolution{};
    ImVec2                                        mFormatButtonMin{};
    ImVec2                                        mFormatButtonMax{};
    ImVec2                                        mFormatTableSize{};
    ImVec2                                        mPreviewMin{};
    ImVec2                                        mPreviewMax{};
    float                                         mInspectorLeft{};
    bool                                          mInitialized{};
    float                                         mFooterHeight{};
    export_layout::ScrollKeeper                   mCardsScroll;
    export_layout::ResumeWatch                    mResume;
    bool                                          mLogScrollRestore{};
    int                                           mTickDraftIn{};
    int                                           mTickDraftOut{};
    bool                                          mPresetsOpen{true};
    PresetDialog                                  mPresetDialog{PresetDialog::None};
    bool                                          mPresetDialogPending{};
    bool                                          mPresetMenuPending{};
    bool                                          mPresetMenuVisible{};
    std::string                                   mPresetTargetId;
    std::array<char, 128>                         mPresetNameBuffer{};
    std::string                                   mPresetStoreError;
    ImVec2                                        mPresetMenuMin{};
    ImVec2                                        mPresetMenuMax{};
    int                                           mRangeDragTick{-1};
    bool                                          mWorldPageRequested{};
};

} // namespace playback::editor::ui

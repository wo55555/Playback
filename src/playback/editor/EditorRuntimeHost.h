#pragma once

#include "playback/configuration/PreferencesStore.h"
#include "playback/game/PlatformHost.h"

#include <atomic>
#include <memory>
#include <mutex>

namespace playback { struct EditorBinding; }
namespace playback::core::recording { class Recorder; }
namespace playback::core::replay { class Replayer; }
namespace playback::exporting { class ExportSession; }
namespace playback::screen::select_replay { class SelectReplayScreen; }
namespace playback::editor::ui { class EditorRootView; }
namespace playback::state {
class EditorContext;
class EditorController;
struct EditorState;
namespace browser { class ReplayBrowserViewModel; }
namespace editor { class EditorViewModel; }
namespace recording { class RecordingViewModel; }
} // namespace playback::state

namespace playback::editor {
class EditorRuntimeHost final {
public:
    EditorRuntimeHost(
        game::IPlatformHost&, core::recording::Recorder&, core::replay::Replayer&, exporting::ExportSession&
    );
    EditorRuntimeHost(game::Context&, core::recording::Recorder&, core::replay::Replayer&, exporting::ExportSession&);
    ~EditorRuntimeHost();
    EditorRuntimeHost(EditorRuntimeHost const&) = delete;
    EditorRuntimeHost& operator=(EditorRuntimeHost const&) = delete;

    [[nodiscard]] EditorBinding binding() noexcept;
    void applyCommands();
    void publish();
    void draw(game::SurfaceMetrics const&, float dtSeconds);
    void onCapabilitiesChanged(game::CapabilitySnapshot const&);
    void flushProject();

private:
    game::IPlatformHost& mHost;
    core::recording::Recorder& mRecorder;
    core::replay::Replayer& mReplayer;
    exporting::ExportSession& mExport;
    configuration::PreferencesStore mPreferences;
    std::unique_ptr<state::EditorContext> mEditorContext;
    std::unique_ptr<state::EditorController> mController;
    std::unique_ptr<state::recording::RecordingViewModel> mRecordingVm;
    std::unique_ptr<state::browser::ReplayBrowserViewModel> mBrowserVm;
    std::unique_ptr<state::editor::EditorViewModel> mEditorVm;
    std::unique_ptr<screen::select_replay::SelectReplayScreen> mBrowserScreen;
    std::unique_ptr<ui::EditorRootView> mEditorRootView;
    mutable std::mutex mFrameMutex;
    std::shared_ptr<state::EditorState const> mFrame;
    std::atomic<bool> mAutoPreview{true};
    bool mVideoExportReady{};
};
} // namespace playback::editor

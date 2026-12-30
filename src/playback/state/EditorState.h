#pragma once

#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/ReplayBrowserState.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace playback::state {

enum class EditorHistoryEventKind : uint8_t {
    None,
    Undo,
    Redo,
};

struct EditorHistoryEvent {
    std::uint64_t          seq{};
    EditorHistoryEventKind kind{EditorHistoryEventKind::None};
    std::string            label;
    size_t                 steps{1};
};

struct EditorCapabilities : core::replay::ReplaySessionCapabilities {
    bool cameraEditing{};
    bool videoEditing{};
    bool videoExport{};
    bool ffmpegVideoExport{};
};

struct ProjectPersistenceState {
    bool        dirty{};
    std::string projectFile;
    std::string error;
    // When the project file was last written this session; empty before the first write.
    std::chrono::system_clock::time_point savedAt{};
    // Seconds until the edits not yet written are autosaved, or -1 when nothing is waiting.
    int autosaveInSeconds{-1};
};

struct ReplayPlayerView {
    std::string uuid;
    std::string name;
    bool        recorder{};
    bool        present{};
    float       x{0.0f};
    float       y{0.0f};
    float       z{0.0f};
    bool        sneaking{false};
    bool        blocking{false};
    bool        usingItem{false};
    bool        onFire{false};
    bool        sleeping{false};
    bool        suffocating{false};
};

struct ReplayEntityView {
    std::string choice;
    std::string label;
    float       distance{};
    bool        mob{};
    // visuals::EntityFilterCategory of the entity, for the render filter that hides it.
    uint8_t filter{};
};

struct ViewportEntityView {
    std::string choice;
    std::string label;
    float       x{};
    float       y{};
    float       z{};
    float       height{};
    float       distance{};
    bool        recorder{};
    bool        player{};
    bool        mob{};
    uint8_t     filter{};
};

struct EditorState {
    bool                                    replayVisible{};
    bool                                    editorVisible{};
    bool                                    hudVisible{};
    bool                                    editorUiHidden{false};
    bool                                    paused{};
    bool                                    seekPending{};
    bool                                    followingRecordedPlayer{};
    bool                                    followThirdPerson{};
    bool                                    allowFreeCamThirdPerson{false};
    bool                                    replayHasServerResourcePacks{};
    bool                                    loadedWithServerResourcePacksDisabled{};
    core::replay::ServerResourcePackStatus  serverResourcePackStatus{core::replay::ServerResourcePackStatus::None};
    bool                                    disableServerResourcePacks{};
    std::string                             recordedGameVersion;
    core::format::ReplayCompatibilityReport compatibilityReport{};
    std::string                             replaySubjectChoice;
    // Last published name of replaySubjectChoice. Kept when that entity is unloaded this frame.
    std::string replaySubjectLabel;
    // The camera track under the playhead, if any.
    std::string                                                  activeCameraId;
    std::string                                                  selectedCameraId; // Preview selection, empty if none.
    bool                                                         previewFreeView{}; // the free camera covers the clips
    bool                                                         timelinePreviewActive{};
    std::vector<ReplayPlayerView>                                replayPlayers;
    std::vector<ReplayEntityView>                                replayEntities;
    std::vector<ViewportEntityView>                              viewportEntities;
    float                                                        playbackSpeed{1.0f};
    int                                                          currentTick{};
    int                                                          totalTicks{};
    bool                                                         canUndo{};
    bool                                                         canRedo{};
    size_t                                                       undoCount{};
    size_t                                                       redoCount{};
    std::string                                                  undoLabel;
    std::string                                                  redoLabel;
    std::vector<std::string>                                     undoHistory;
    std::vector<std::string>                                     redoHistory;
    EditorHistoryEvent                                           historyEvent;
    std::shared_ptr<state::editing::model::EditorStateExt const> project;
    keyframe::CameraTimelineHandle                               cameraTimeline;
    std::optional<keyframe::CameraRenderState>                   sampledCameraState;
    EditorCapabilities                                           capabilities;
    ProjectPersistenceState                                      persistence;
    exporting::ExportStatus                                      exportStatus;
    ReplayBrowserState                                           browser;
    // World name of the open replay, for default export file names.
    std::string activeReplayWorldName;
};

} // namespace playback::state

#pragma once

#include "playback/core/format/PlaybackMeta.h"
#include "playback/state/EditorState.h"
#include "playback/state/ReplayBrowserState.h"
#include "playback/state/editing/models/CameraKeyframe.h"

#include <filesystem>
#include <memory>
#include <string>
#include <utility>

namespace playback::testing::builders {

[[nodiscard]] inline core::format::PlaybackMeta
makeSampleMeta(std::string name = "TestReplay", std::string gameVersion = "1.26.60", int protocolVersion = 944) {
    core::format::PlaybackMeta meta;
    meta.schemaVersion   = core::format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "00000000-0000-4000-8000-000000000001";
    meta.name            = std::move(name);
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 200;
    meta.gameVersion     = std::move(gameVersion);
    meta.protocolVersion = protocolVersion;
    meta.storageVersion  = 10;
    return meta;
}

[[nodiscard]] inline state::ReplayBrowserEntry
makeSampleReplayItem(std::string name = "Clip01", std::filesystem::path path = "Clip01.mcpr", int durationMs = 10000) {
    state::ReplayBrowserEntry entry;
    entry.path              = std::move(path);
    entry.replayId          = name;
    entry.replayName        = std::move(name);
    entry.worldName         = "TestWorld";
    entry.gameVersion       = "1.26.60";
    entry.protocolVersion   = 944;
    entry.compatibilityMode = core::format::ReplayCompatibilityMode::SameProtocol;
    entry.durationTicks     = durationMs > 0 ? durationMs / 50 : 0;
    entry.totalTicks        = entry.durationTicks;
    entry.canOpen           = true;
    return entry;
}

[[nodiscard]] inline state::EditorState makeSampleEditorState(int durationTicks = 200, double currentTick = 0.0) {
    auto project         = std::make_shared<state::editing::model::EditorStateExt>();
    project->projectName = "TestProject";
    project->totalTicks  = durationTicks;
    project->currentTick = static_cast<int>(currentTick);

    state::EditorState state;
    state.replayVisible       = true;
    state.editorVisible       = true;
    state.recordedGameVersion = "1.26.60";
    state.totalTicks          = durationTicks;
    state.currentTick         = static_cast<int>(currentTick);
    state.project             = std::move(project);
    return state;
}

[[nodiscard]] inline std::pair<int, state::editing::model::CameraKeyframe>
makeSampleCameraKeyframe(int tick, float x, float y, float z, float yaw = 0.0f, float pitch = 0.0f, float fov = 70.0f) {
    state::editing::model::CameraKeyframe keyframe;
    keyframe.position = state::editing::model::Vec3{x, y, z};
    keyframe.yaw      = yaw;
    keyframe.pitch    = pitch;
    keyframe.fov      = fov;
    return {tick, std::move(keyframe)};
}

} // namespace playback::testing::builders

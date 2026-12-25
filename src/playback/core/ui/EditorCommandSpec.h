#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace playback::core::ui {

enum class EditorCommandId : uint8_t {
    AddKeyframe,
    SplitClip,
    AddMarker,
    SpeedTool,
    MoreMenu,
    UpdatePose,
    CycleEasing,
    LookAtTarget,
    Duplicate,
    Delete,
    TrimIn,
    TrimOut,
    ToggleExport,
};

enum class ContextStripMode : uint8_t {
    Global,
    KeyframeSelected,
    ClipSelected,
};

inline constexpr std::size_t kContextStripCommandCount = 5;

[[nodiscard]] constexpr std::array<EditorCommandId, kContextStripCommandCount>
contextStripCommands(ContextStripMode mode) noexcept {
    switch (mode) {
    case ContextStripMode::KeyframeSelected:
        return {
            EditorCommandId::UpdatePose,
            EditorCommandId::CycleEasing,
            EditorCommandId::LookAtTarget,
            EditorCommandId::Duplicate,
            EditorCommandId::Delete,
        };
    case ContextStripMode::ClipSelected:
        return {
            EditorCommandId::SplitClip,
            EditorCommandId::TrimIn,
            EditorCommandId::TrimOut,
            EditorCommandId::ToggleExport,
            EditorCommandId::Delete,
        };
    case ContextStripMode::Global:
    default:
        return {
            EditorCommandId::AddKeyframe,
            EditorCommandId::SplitClip,
            EditorCommandId::AddMarker,
            EditorCommandId::SpeedTool,
            EditorCommandId::MoreMenu,
        };
    }
}

[[nodiscard]] constexpr std::string_view editorCommandName(EditorCommandId id) noexcept {
    switch (id) {
    case EditorCommandId::AddKeyframe:
        return "add_keyframe";
    case EditorCommandId::SplitClip:
        return "split_clip";
    case EditorCommandId::AddMarker:
        return "add_marker";
    case EditorCommandId::SpeedTool:
        return "speed_tool";
    case EditorCommandId::MoreMenu:
        return "more_menu";
    case EditorCommandId::UpdatePose:
        return "update_pose";
    case EditorCommandId::CycleEasing:
        return "cycle_easing";
    case EditorCommandId::LookAtTarget:
        return "look_at_target";
    case EditorCommandId::Duplicate:
        return "duplicate";
    case EditorCommandId::Delete:
        return "delete";
    case EditorCommandId::TrimIn:
        return "trim_in";
    case EditorCommandId::TrimOut:
        return "trim_out";
    case EditorCommandId::ToggleExport:
        return "toggle_export";
    default:
        return "";
    }
}

[[nodiscard]] constexpr std::string_view contextStripModeName(ContextStripMode mode) noexcept {
    switch (mode) {
    case ContextStripMode::KeyframeSelected:
        return "keyframe_selected";
    case ContextStripMode::ClipSelected:
        return "clip_selected";
    case ContextStripMode::Global:
    default:
        return "global";
    }
}

} // namespace playback::core::ui
